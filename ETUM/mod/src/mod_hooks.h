#pragma once
// ============================================================
// PURPOSE: Native-body hook declarations for SetAdminCred, UpdateChat,
//          GetChatMessage, and K2_OnLogout. Game-thread call queue interface
//          for HeartbeatThread-driven controller validation.
//
//          Camera-manager hooking (ServerUpdateCamera / GetCameraRotation /
//          GetCameraLocation / GetPlayerViewPoint) has been REMOVED — ETUM
//          listener orientation is read directly from
//          AController::ControlRotation in the position poll
//          (mod_heartbeat.cpp), so no camera-manager UFunction needs to be
//          hooked or called any more. See
//          for the current camera model.
//
// Notes:
//   ARCHITECTURE CHANGE:
//   ProcessEvent hooking NEVER fires on this engine fork — confirmed
//   via live three-method test. The ONLY confirmed-working strategy
//   is a direct MinHook inline hook on each individual UFunction's
//   native C++ body (UFunction+0xD8). There is NO shared dispatch
//   point. EVERY hooked function gets its OWN independent native
//   body hook, found via mod_offset_scanner's GUObjectArray walk:
//             • SetAdminCred        — PRIMARY, confirmed firing live
//             • UpdateChat          — same method, own hook
//             • GetChatMessage      — same method, own hook (fallback mode)
//             • K2_OnLogout         — same method, own hook (optional/exploratory)
//   Only ONE of UpdateChat/GetChatMessage is actually installed at
//   a time (config toggle), same as before — but whichever one is
//   chosen now gets hooked directly by its own native body address,
//   not dispatched through a shared intercept.
//   Native body calling convention (UE5, Microsoft x64 __fastcall):
//             void (UObject* context, FFrame* fframe, void* result)
//               context = the owning UObject* (RCX)
//               fframe  = FFrame* (RDX)  → Locals at fframe+0x28
//               result  = void* (R8, unused for void functions)
//   Every hook handler below uses this exact signature.
//   SetAdminCred: bIsAdminCred (bool) at FFrame->Locals+0x00.
//   SteamId FString at context+0x780 — read directly, no UFunction call.
//   UpdateChat parms (FFrame->Locals layout):
//             +0x00  FText Sender (0x10, opaque)
//             +0x10  FText Text   (0x10, opaque)
//             +0x20  FString SteamId (Data/Num/Max)
//             +0x30  uint8 ChatMode
//             +0x31  bool bIsDev
//             +0x32  bool bIsAdmin
//   GetChatMessage parms (FFrame->Locals layout):
//             +0x00  FText NewText (0x10, opaque)
//             +0x18  UObject* ChatPlayerController (sender)
//             +0x20  uint8 ChatMode
//             +0x28  FText NoFilterMsg (0x10, opaque)
//   DRAIN: DrainUFunctionCallQueue() is called from HeartbeatThread's
//   15-second cycle — no longer tied to any hook callback (there is
//   no longer a single chokepoint hook to drain from). The queued
//   lambdas only do direct memory reads (controller pointer
//   validation), so running them off the heartbeat thread is safe.
//   If any native body RVA shifts after a patch, offsets.ini must be
//   refreshed (automatic update or UpdateOffsets.bat) and the server
//   restarted to re-resolve.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <mutex>
#include <vector>
#include <functional>
#include <string>

namespace ETUM {

// ── Native body hook function type ─────────────────────────────────────────────
// UE5 native function body signature (Microsoft x64 ABI / __fastcall):
//   RCX = UObject* context
//   RDX = FFrame*  fframe   (Locals at fframe+0x28)
//   R8  = void*    result   (null / unused for void functions)
using NativeBodyFn = void(__fastcall*)(void* context, void* fframe, void* result);

// ── Trampoline pointers — one per independently-hooked native body ────────────
// Each hook target has its own MinHook trampoline ("call the original") since
// each is a separate MH_CreateHook call on a separate address. None of these
// share a dispatch point.
extern NativeBodyFn g_originalSetAdminCred;
extern NativeBodyFn g_originalUpdateChat;
extern NativeBodyFn g_originalGetChatMessage;
extern NativeBodyFn g_originalK2OnLogout;   // best-effort/exploratory
// g_originalGetCharacterData REMOVED — see mod_hooks.cpp's removal note;
// GetCharacterData is now called via ProcessEvent (mod_dino_restore.cpp),
// not hooked.

//
// ATIPlayerController::RequestRespawn's native body — see
// HookedRequestRespawn's own declaration comment below for the full
// rationale. This hook is NOT part of the restore feature's own call
// path — it exists purely to observe a REAL, successful, player-driven
// RequestRespawn call's actual parameter bytes (especially the ZoneName
// FText, suspected to be a TSharedRef internally, not FString-shaped —
// see CallRequestRespawn's own comment in mod_dino_apply.cpp) so this
// project's own outgoing RequestRespawn call (mod_dino_apply.cpp) can be
// corrected against ground truth instead of another guess.
extern NativeBodyFn g_originalRequestRespawn;

// Native
// body of AddSpawnRequest, hooked DIAGNOSTIC-ONLY the same way as
// RequestRespawn — fires on EVERY spawn (including a player's very first
// login), removing the "someone has to die/respawn first this session"
// dependency the RequestRespawn-only capture had.
extern NativeBodyFn g_originalAddSpawnRequest;

// ATICharacterBase::ApplyDamage's native body. The only hook in
// this project on a combat code path — it fires once per direct hit,
// server-wide — so its handler bails as early as possible. See
// HookedApplyDamage.
extern NativeBodyFn g_originalApplyDamage;

// Real, live-observed
// pointers captured by HookedRequestRespawn/HookedAddSpawnRequest from
// genuine calls, for reuse in this project's own OUTGOING RequestRespawn/
// AddSpawnRequest calls, which had been sending these two specific regions
// as all-zero — confirmed wrong for both (see the "SpawnActor + Possess
// pivot" section of for the full evidence trail).
//
// IMPORTANT — the two fields have DIFFERENT persistence models; do not
// treat them symmetrically:
//
// - g_capturedCustomizerVtableRva: FCustomizerDataBase's vtable pointer
//   (first 8 bytes of CustomizerData) — it inherits FTableRowBase, a
//   polymorphic base (see Shared-Solution-main's own BIND_STRUCT comment).
//   A vtable lives in the module's own read-only data, so it's genuinely
//   image-relative and a per-BUILD constant. Stored as an RVA (offset from
//   imageBase), persisted to <paDir>\data\misc\spawn_capture.json, and valid to reuse
//   across server restarts (reconstructed as imageBase + this RVA).
//
// - g_capturedZoneNameObjectPtr: FText's Object pointer (ZoneName
//   parameter) — almost certainly a pointer to FText's "empty text"
//   singleton, always observed paired with a null reference-controller.
//   Correction: this is a per-process HEAP pointer, NOT an
//   image-relative address — a real observation
//   (zoneNameObjectPtr=0x1C9D8080280) sits ~2 orders of magnitude below a
//   same-session customizerVtablePtr's image-base-range value, ruling out
//   the image-relativity this field was originally assumed to have (the
//   earlier "low bits matched across sessions" evidence was almost
//   certainly heap-allocator determinism, not image-relativity). Stored as
//   a RAW ABSOLUTE POINTER, SESSION-LOCAL ONLY — never persisted to disk,
//   never reconstructed via imageBase math, since a heap address from a
//   previous process launch is meaningless under a new session's ASLR/heap
//   layout and would silently produce a bogus, likely-crashing pointer if
//   reused. Reconstructed at use time by copying this pointer directly (no
//   imageBase math), with the trailing 8 bytes (the reference controller)
//   always written as 0 to match every real observation so far.
//
// Persisted to <paDir>\data\misc\spawn_capture.json — see LoadCapturedSpawnRvas/
// SaveCapturedSpawnRvas below — but ONLY the vtable RVA is written there.
// Loaded at startup so a previously-observed vtable value (and, via
// SeedZoneNameObjectPtr below, a Conv_StringToText-derived ZoneName value)
// are BOTH available immediately, before any hook has fired this session or
// any player has spawned.
//
// Update: the
// two fields now have INDEPENDENT validity flags —
// g_capturedCustomizerVtableValid and g_capturedZoneNameValid — rather than
// one shared flag that required both together. g_capturedCustomizerVtableRva
// becomes valid as soon as either a disk cache loads or a live hook fires.
// g_capturedZoneNameObjectPtr becomes valid as soon as EITHER a live hook
// fires OR SeedZoneNameObjectPtr() succeeds at startup (see mod_main.cpp's
// call site) — in practice the startup seed should make it valid before any
// player even logs in, removing the old "needs a live respawn observed this
// session first" requirement for ZoneName specifically. The vtable side
// still has that requirement on a truly fresh install with no
// spawn_capture.json yet (unchanged, pre-existing, lower-priority limitation
// — a vtable can't be produced by calling an engine function the way an
// empty FText can). Each use site checks its own field's flag and falls
// back to zero for JUST that field with a clear warning log if it isn't
// ready yet (CallRequestRespawn/RestoreDinoFromSnapshot), not a hard failure.
extern uint64_t g_capturedZoneNameObjectPtr;   // raw absolute pointer, session-local, NOT persisted
extern uint64_t g_capturedCustomizerVtableRva; // image-relative RVA, persisted
extern bool     g_capturedZoneNameValid;         // independent — see comment above for why split
extern bool     g_capturedCustomizerVtableValid;

// Seeds g_capturedZoneNameObjectPtr
// directly from a real UKismetTextLibrary::Conv_StringToText call (see
// mod_main.cpp's call site + mod_hooks.cpp's own definition comment) —
// removes the "needs a live spawn observed this session first" limitation
// for ZoneName specifically. Safe to call multiple times; safe to call even
// if a live hook has already seeded a value (simply overwrites with another
// plausible one — both sources produce the same real, valid kind of pointer).
void SeedZoneNameObjectPtr(uintptr_t zoneNameObjectPtr);

// The actual entry point mod_main.cpp
// calls once at startup (after the offset scan). Internally calls the real
// UKismetTextLibrary::Conv_StringToText via ProcessEvent with an empty
// FString, then feeds the result into SeedZoneNameObjectPtr above. See that
// function's own definition comment in mod_hooks.cpp for the full ABI/safety
// rationale. Safe no-op (with a clear warning log) if Conv_StringToText or
// the SaveManager CDO weren't resolved this session, or if the call itself
// SEH-faults — falls back to the pre-existing "needs a live spawn observed
// this session" behavior either way, never a hard failure.
void SeedZoneNameObjectPtrFromEngine();

// Loads a previously-persisted capture from <paDir>\data\misc\spawn_capture.json, if
// present, into the globals above. Call once at startup, before installing
// the RequestRespawn/AddSpawnRequest hooks — safe to call even if the file
// doesn't exist (leaves the globals at their default-invalid state; not an
// error, just "no prior capture on this server yet"). Returns true if a
// capture was successfully loaded.
bool LoadCapturedSpawnRvas(const std::wstring& paDir);

// Atomically writes the current g_capturedCustomizerVtableRva to
// <paDir>\data\misc\spawn_capture.json (temp file + MoveFileExW, same pattern as
// PlayerStore::overwriteFile). g_capturedZoneNameObjectPtr is deliberately
// NOT written — see that global's own declaration comment for why. Called
// internally by the hooks whenever the vtable RVA changes — not meant to be
// called from outside mod_hooks.cpp directly, but exposed here in case a
// future feature needs to force a re-save.
bool SaveCapturedSpawnRvas(const std::wstring& paDir);

// ── Game-thread call queue ─────────────────────────────────────────────────────
// HeartbeatThread enqueues controller-validation lambdas here.
// DrainUFunctionCallQueue() is called from HeartbeatThread's 15-second cycle.
// The lambdas only do memory reads (no UFunction calls), so they are safe to
// run on the heartbeat thread directly.
void EnqueueGameThreadCall(std::function<void(void* unused)> fn);

// Drain all queued calls immediately. Call from HeartbeatThread on each
// 15-second presence refresh cycle.
void DrainUFunctionCallQueue(void* /*unused*/);

// Called from HeartbeatThread: queues a controller-address validation check
// and potential presence eviction for the given steam ID.
void QueuePresenceEviction(const std::wstring& steamId);

// ── Hook lifecycle ─────────────────────────────────────────────────────────────

// Install the PRIMARY hook: SetAdminCred native body.
// sacAddr = g_scanResults.setAdminCredBody (the native body found by the
// GUObjectArray scan). Confirmed firing live.
// Returns true on success. Calls MH_Initialize() internally (idempotent —
// treats MH_ERROR_ALREADY_INITIALIZED as success).
bool InstallSetAdminCredHook(uintptr_t sacAddr);

// Install the chat hook — exactly ONE of UpdateChat or GetChatMessage native
// body, selected by config (g_cfg.chatHook). bodyAddr is the resolved native
// body address for whichever target was selected; isUpdateChatMode tells the
// installer which handler function to bind.
// Returns true on success.
bool InstallChatHook(uintptr_t bodyAddr, bool isUpdateChatMode);

// Install BOTH UpdateChat and GetChatMessage native-body hooks simultaneously,
// independent of g_cfg.chatHook. This lets both fire side-by-side so their
// decoded params can be cross-checked in the log (see mod_chat_hook.cpp's
// DIAG/TRACE param-validation logging). g_cfg.chatHook still selects which
// ONE of the two is authoritative for player-store persistence
// (chat_log.txt / sessions.ndjson) — both log at DIAG regardless of which
// is primary, so switching chat_hook no longer requires a restart just to
// see the other hook's raw firing/decoding behavior.
// Returns true if AT LEAST ONE of the two hooks installed successfully.
bool InstallBothChatHooks(uintptr_t updateChatBodyAddr, uintptr_t getChatMessageBodyAddr);

// Install the optional, exploratory K2_OnLogout native body hook.
// logoutAddr = resolved native body address (0 = skip, not an error — this
// hook has a documented history of not firing on this build at all; the log
// watcher remains the primary disconnect signal regardless of whether this
// installs or fires). Returns true on success (or trivially true if
// logoutAddr == 0).
bool InstallK2OnLogoutHook(uintptr_t logoutAddr);

// Install the
// DIAGNOSTIC-ONLY RequestRespawn native body hook. respawnAddr = resolved
// native body address (0 = skip). This hook never blocks or modifies a
// real call — it only logs FFrame->Locals' raw bytes, then passes through
// to the original unconditionally. Returns true on success.
bool InstallRequestRespawnHook(uintptr_t respawnAddr);

// Install
// the DIAGNOSTIC-ONLY AddSpawnRequest native body hook. spawnAddr =
// resolved native body address (0 = skip). Same never-blocks,
// always-passes-through posture as every other hook in this file.
bool InstallAddSpawnRequestHook(uintptr_t spawnAddr);

// Install the ApplyDamage native body hook. 0 = skip, and
// skipping is not a failure — without it attribution falls back entirely to
// the server-log kill records. The CALLER checks killfeedEnabled first.
bool InstallApplyDamageHook(uintptr_t applyDamageAddr);

// InstallGetCharacterDataHook REMOVED — confirmed never fires (hooking
// only intercepts reflected UFunction calls; the engine's internal save
// cycle calls the real C++ implementation directly). See
// mod_dino_restore.cpp's CallAndCaptureNow for the working replacement
// (calls via ProcessEvent instead).

// Disable and remove ALL MinHook hooks (all independently-installed native
// body hooks). Called from modMain shutdown.
void UninstallHooks();

// ── Hook handlers — native body signature, one independent MinHook each ───────

// SetAdminCred — PRIMARY hook. Fires on connect + ~8 min heartbeat.
// context = ATIPlayerController*
// fframe  = FFrame* — Locals at fframe+0x28, bIsAdminCred (bool) at Locals+0x00
// SteamId: mem::readFStringW(context + 0x780) — read directly, no UFunction call.
void __fastcall HookedSetAdminCred(void* context, void* fframe, void* result);

// UpdateChat — experimental chat hook. Fires once per message server-side.
// context = ATIPlayerController* (the SENDER's controller, since UpdateChat is
//           called on the sender side).
// fframe  = FFrame* — Locals at fframe+0x28.
//           SteamId FString at Locals+0x28, ChatMode at Locals+0x30,
//           bIsDev at Locals+0x31, bIsAdmin at Locals+0x32.
void __fastcall HookedUpdateChat(void* context, void* fframe, void* result);

// GetChatMessage — safe fallback chat hook. Fires once per RECEIVER.
// context = ATIPlayerController* (the RECEIVING controller).
// fframe  = FFrame* — Locals at fframe+0x28.
//           ChatPlayerController* (sender) at Locals+0x18, ChatMode at Locals+0x28.
void __fastcall HookedGetChatMessage(void* context, void* fframe, void* result);

// K2_OnLogout — no longer a disconnect signal, see
// mod_hooks.cpp's own comment on this hook for the full history. Confirmed
// to fire every server tick, which is why it's kept installed
// at all — it's the primary drain point for the game-thread notification
// pump. context = the UObject the UFunction is called on (the game mode
// instance — e.g. ATIGameModeBase* / its Blueprint child). Per
// AGameModeBase's engine signature, the single parameter is
// `AController* ExitingController`, expected at FFrame->Locals+0x00 (an
// 8-byte pointer — no other params). If ExitingController resolves to a
// live ATIPlayerController*, its SteamId is read directly at
// controller+ti_SteamId (same field every other hook in this file already
// reads) purely for the rate-limited liveness log line — it is NOT passed
// to evictNow() any more.
void __fastcall HookedK2OnLogout(void* context, void* fframe, void* result);

// HookedGetCharacterData REMOVED — see the InstallGetCharacterDataHook
// removal note above.

// Admin Restore, RequestRespawn investigation: FText ground-truth
// capture. Native body of ATIPlayerController::RequestRespawn, hooked
// DIAGNOSTIC-ONLY via MinHook at its UFunction+0xD8 address (same technique
// as every other hook in this file). NEVER blocks, modifies, or
// delays a real call: always calls g_originalRequestRespawn through at the
// end, unconditionally, so normal player respawns are completely
// unaffected by this hook's presence.
//
// context = ATIPlayerController* (the respawning player's own controller —
// RequestRespawn is an instance method).
// fframe  = FFrame* — Locals at fframe+0x28.
//
// Purpose: this project's own OUTGOING call to RequestRespawn
// (mod_dino_apply.cpp's CallRequestRespawn) SEH-faulted before
// RequestRespawn's own internal logic even ran — consistent with a bad
// argument-extraction/copy-construction step, not a fault inside the
// function body itself. Leading suspect: ZoneName (an FText parameter)
// was sent as 16 zeroed bytes, treating it like an FString — but FText is
// actually a TSharedRef<ITextData> internally (reference-counted, NOT
// FString-shaped), so an all-zero region is a broken/null shared
// reference, not a valid empty FText. This hook logs a generous raw-byte
// window of FFrame->Locals (enough to cover this project's ENTIRE assumed
// 0x118-byte params layout, plus margin) from a REAL, successful,
// player-driven call, so the actual byte pattern — for ZoneName
// specifically, and for cross-checking every other assumed offset in the
// same layout — can be read directly from ground truth instead of guessed
// again.
void __fastcall HookedRequestRespawn(void* context, void* fframe, void* result);

// Native
// body of AddSpawnRequest, hooked DIAGNOSTIC-ONLY — same posture as
// HookedRequestRespawn above (never blocks, delays, or modifies a real
// call; always passes through to g_originalAddSpawnRequest unconditionally).
//
// context = the GameMode instance (AddSpawnRequest is a GameMode method,
// unlike RequestRespawn which is a PlayerController method).
// fframe  = FFrame* — Locals at fframe+0x28, same FTISpawnData layout this
// project's own outgoing AddSpawnRequest calls already use (spawn::ZoneName
// = 0x128, spawn::CustomizerData = 0x50 — both independently confirmed via
// this project's own successful restore, not re-derived here).
//
// Purpose: capture the SAME two regions RequestRespawn's own hook already
// captures (see g_capturedZoneNameObjectPtr/g_capturedCustomizerVtableRva in
// this header) from a SECOND, more frequent source — AddSpawnRequest fires on
// every spawn, including a player's very first login, where RequestRespawn
// alone would not yet have fired this session. Writes into the SAME shared
// capture globals; whichever hook fires first populates them, and either
// keeps them fresh afterward.
void __fastcall HookedAddSpawnRequest(void* context, void* fframe, void* result);

// ATICharacterBase::ApplyDamage. Never blocks or modifies.
//
// context = the ATTACKER's own ATICharacterBase (it is an instance method
//           on the attacker), which is what makes this the attribution hook.
// fframe  = FFrame* — Locals at fframe+0x28.
//
// Real signature, from TICharacterBase.h:
//   UFUNCTION(BlueprintCallable, Reliable, Server, WithValidation)
//   void ApplyDamage(ATICharacterBase* Target, const float Distance,
//                    bool bDamage, const FString& ClassPath, ...);
//
// Only the first three parameters are read, and all sit before the first
// FString, so none of the FVector-is-double layout risk applies:
//   Locals+0x00  ATICharacterBase* Target
//   Locals+0x08  float Distance
//   Locals+0x0C  bool  bDamage
//
// KNOWN LIMITATION: this fires for player-initiated attacks and for SOME AI
// attack paths, but not all — a confirmed AI kill has been observed with
// zero hook entries for the entire run. That gap is why the server-log kill
// record exists alongside it as a fallback (see mod_killfeed.h).
void __fastcall HookedApplyDamage(void* context, void* fframe, void* result);

} // namespace ETUM
