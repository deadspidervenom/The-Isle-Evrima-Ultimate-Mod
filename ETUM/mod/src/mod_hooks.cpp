// ============================================================
// PURPOSE: Native-body MinHook installation and handlers for SetAdminCred
//          (primary), UpdateChat / GetChatMessage (chat, config-toggled),
//          and K2_OnLogout (optional/exploratory disconnect signal).
//          Game-thread call queue for HeartbeatThread-driven controller
//          validation.
//
//          Camera-manager hooking (ServerUpdateCamera) has been REMOVED.
//          ETUM listener orientation is read directly from
//          AController::ControlRotation in the position poll
//          (mod_heartbeat.cpp) — no camera-manager UFunction is hooked or
//          called any more.
//
// Notes:
//   ARCHITECTURE:
//   ProcessEvent hooking NEVER fires on this engine fork. The ONLY
//   confirmed-working strategy is a direct MinHook inline hook on
//   each individual UFunction's native C++ body (UFunction+0xD8).
//   EVERY hooked function below — SetAdminCred, UpdateChat,
//   GetChatMessage, K2_OnLogout — gets its OWN independent
//   MH_CreateHook call on its OWN native body address (resolved by
//   mod_offset_scanner.cpp's GUObjectArray walk). There is no shared
//   dispatch table and no FName-based runtime routing — FName
//   matching is used ONLY during the one-time startup scan to find
//   each target's native body address.
//
//   Native body calling convention (UE5, Microsoft x64 __fastcall):
//             void (UObject* context, FFrame* fframe, void* result)
//               context = the owning UObject* (RCX)
//               fframe  = FFrame* (RDX)
//               result  = void* (R8, unused for void functions)
//   FFrame->Locals is at fframe+0x28 — this is where every hooked
//   function's actual parameters live (confirmed live for
//   SetAdminCred: bIsAdminCred bool at Locals+0x00).
//
//   SetAdminCred: context = ATIPlayerController*.
//   SteamId FString at context+0x780 — READ DIRECTLY. No UFunction
//   call (e.g. GetSteamId()) is needed or used anywhere in this file.
//   bIsAdminCred (bool) at FFrame->Locals+0x00.
//
//   UpdateChat: context = SENDER's ATIPlayerController*.
//   FFrame->Locals: SteamId FString at +0x20, ChatMode at +0x30,
//   bIsDev at +0x31, bIsAdmin at +0x32 (see mod_chat_hook.h).
//
//   GetChatMessage: context = RECEIVING ATIPlayerController*.
//   FFrame->Locals: ChatPlayerController* (sender) at +0x18,
//   ChatMode at +0x20 (see mod_chat_hook.h).
//
//   DRAIN: DrainUFunctionCallQueue() is called from HeartbeatThread's
//   15-second cycle (see mod_heartbeat.cpp) — NOT from inside any
//   hook callback. There is no single chokepoint hook to drain from
//   any more, and the queued lambdas only do direct memory reads
//   (controller pointer re-validation), so running them off the
//   heartbeat thread is safe and removes the dependency on any
//   particular hook firing.
//
//   IP-LINKING DIAGNOSTIC (NEW): NetConnection::RemoteAddr at the
//   previously-assumed offset +0xA8 reads back the literal, valid,
//   internally-consistent string "unreal" — not garbage, not an
//   unreadable pointer., this means either (a)
//   +0xA8 is a real FString field on this build, just not
//   RemoteAddr, or (b) the whole offset was derived against the
//   wrong class/build. DumpNetConnectionWindow() below is the
//   diagnostic tool for this: it scans a wide byte range
//   of the NetConnection object looking for every FString-shaped
//   field (not just the one at +0xA8) and flags any whose decoded
//   content is IP-shaped. Run with debug_level=4 (TRACE) and have a
//   real player connect; grep the log for "NetConnScan" and look for
//   the "<-- IP-SHAPED CANDIDATE" tag. This is diagnostic-only — it
//   is NOT used anywhere in the actual per-connect link path, which
//   still reads only the single +0xA8 field until a corrected offset
//   is confirmed and hardcoded (see mod_config.h::netconn_RemoteAddr).
//
// LOGGING STRATEGY:
//   - HookedSetAdminCred logs at BASIC on every fire (critical for player
//     linking — must be visible at debugLevel=1 in production).
//   - Chat hooks log at DIAG/TRACE to avoid noise at high player counts.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>
#include <vector>
#include <functional>
#include <unordered_map>
#include <atomic>

#include "mod_hooks.h"
#include "mod_game_thread_pump.h"   // DrainGameThreadWork, called from HookedAddSpawnRequest below
#include "mod_chat_hook.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_config.h"
#include "mod_presence.h"
#include "mod_player_store.h"
#include "mod_snapshot.h"
#include "mod_coord_converter.h"
#include "mod_offset_scanner.h"  // ScanResults type + g_scanResults extern
#include "mod_companion_admin.h"
#include "mod_companion_bans.h"
#include "mod_companion_config.h"
#include "mod_features.h"          // Bans feature gate on the ban-enforcement backstop below
#include "mod_companion_credentials.h"
#include "mod_companion_points.h"   // g_playtimeAccrual.NotifyPlayerConnected — real connect timestamp for playtime tracking
#include "mod_killfeed.h"           // ResolveCombatant/RecordHit — the ApplyDamage hook's only job
// mod_dino_restore.h include REMOVED — GetCharacterData is no longer
// hooked from here, see mod_dino_restore.cpp for the call-based approach.

#include "MinHook.h"

namespace ETUM {

// Forward declaration — defined in mod_main.cpp
extern InjConfig g_cfg;

// ── Globals: one trampoline pointer per independently-hooked native body ──────

NativeBodyFn g_originalSetAdminCred       = nullptr;
NativeBodyFn g_originalUpdateChat         = nullptr;
NativeBodyFn g_originalGetChatMessage     = nullptr;
NativeBodyFn g_originalK2OnLogout         = nullptr;   // best-effort/exploratory
NativeBodyFn g_originalRequestRespawn     = nullptr;   // diagnostic-only
NativeBodyFn g_originalAddSpawnRequest    = nullptr;   // diagnostic-only
NativeBodyFn g_originalApplyDamage        = nullptr;   // combat path — see HookedApplyDamage

//
// See mod_hooks.h's own declaration comments for the full rationale.
//
// Correction: g_capturedZoneNameObjectPtr is NOT an
// image-relative address, despite what the earlier "low bits matched across
// two sessions" cross-session comparison suggested. A live observation
// (zoneNameObjectPtr=0x1C9D8080280 vs. a same-session customizerVtablePtr=
// 0x7FF65FD931E8) shows it's ~2 orders of magnitude smaller than the image
// base range — i.e. a genuine per-process HEAP pointer, not a static image
// address. Storing it as (ptr - imageBase) underflows (ptr < imageBase) into
// a huge wrapped value; on reload, imageBase + that garbage RVA reconstructs
// a bogus pointer, which is exactly the kind of value that produces an SEH
// fault when AddSpawnRequest dereferences it as ZoneName's Object pointer.
// The earlier "low bits matched" evidence was almost certainly a coincidence
// of the heap allocator's own determinism for an early, fixed-size
// allocation, not proof of image-relativity.
//
// Fix: only g_capturedCustomizerVtableRva (genuinely image-relative — a
// vtable lives in the module's own read-only data) is stored as an RVA and
// persisted to disk. g_capturedZoneNameObjectPtr is a raw absolute pointer,
// SESSION-LOCAL ONLY — never persisted, never reconstructed via imageBase
// math — since a heap address from a previous process launch is not valid
// under the new session's ASLR/heap layout. This reintroduces the
// documented pre-RVA-persistence limitation for this one field only: a
// fresh server restart needs at least one real RequestRespawn/AddSpawnRequest
// observed before an admin restore has a real value to reuse.
uint64_t g_capturedZoneNameObjectPtr      = 0;   // raw absolute pointer, session-local, NOT persisted
uint64_t g_capturedCustomizerVtableRva    = 0;   // image-relative, persisted
// Split:
// previously one shared g_capturedRequestRespawnBytesValid flag required
// BOTH pointers to be observed together before either was trusted. Now that
// ZoneName can be seeded independently at startup (SeedZoneNameObjectPtr,
// called from mod_main.cpp via UKismetTextLibrary::Conv_StringToText — see
// that function's own comment for why), the two fields can become valid at
// different times and need independent flags. Each field's own use site
// checks its own flag and falls back to zero (unchanged pre-existing
// behavior) if that ONE field isn't ready yet, rather than both being held
// back by whichever field is slower to arrive.
bool     g_capturedZoneNameValid          = false;
bool     g_capturedCustomizerVtableValid  = false;

// <paDir>\data\misc\spawn_capture.json
// (moved under data\misc\ — was <paDir>\spawn_capture.json) —
// see LoadCapturedSpawnRvas/SaveCapturedSpawnRvas below. Hand-rolled minimal
// read/write for this ONE, fixed-shape file — not a general JSON parser —
// since the persisted content is just two hex numbers; pulling in a full
// JSON dependency for that would be more machinery than the problem needs.
static std::wstring SpawnCaptureFilePath(const std::wstring& paDir)
{
    return paDir + L"\\data\\misc\\spawn_capture.json";
}

// Forward declaration — SaveCapturedSpawnRvas is defined further down this
// file, but UpdateCapturedSpawnRvasIfChanged (used by both hooks, defined
// before either) needs to call it.
bool SaveCapturedSpawnRvas(const std::wstring& paDir);

// Shared by both hooks. The two
// pointers have genuinely DIFFERENT validity/persistence models — see the
// "CORRECTION" comment on the globals above — so they're validated and
// stored separately rather than with one shared imageBase-relative check:
//
// - customizerVtablePtr: must be > imageBase (a real vtable lives inside
//   the module image; this is a real validity floor for it). Stored as an
//   RVA and persisted to disk — safe across restarts.
// - zoneNameObjectPtr: a heap pointer, legitimately NOT required to be
//   above imageBase (and observed NOT to be). Validity floor here is just
//   "non-null and a canonical user-space address" — not an imageBase
//   comparison, which would (and did) reject genuine, correct values.
//   Stored as a raw absolute pointer, SESSION-LOCAL ONLY — never persisted,
//   since a heap address from a prior process launch is meaningless under a
//   new session's ASLR/heap layout.
static bool IsPlausibleHeapPointer(uintptr_t p)
{
    // Non-null, and within the canonical x64 user-space range
    // (0x0000000000010000 .. 0x00007FFFFFFFFFFF) — cheap floor against an
    // obviously-garbage/uninitialized read, without assuming anything about
    // WHERE in that range a heap pointer should land (unlike the old,
    // wrong, imageBase-relative check).
    return p >= 0x10000ULL && p <= 0x00007FFFFFFFFFFFULL;
}

static void UpdateCapturedSpawnRvasIfChanged(uintptr_t zoneNameObjectPtr, uintptr_t customizerVtablePtr)
{
    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    bool zoneOk = IsPlausibleHeapPointer(zoneNameObjectPtr);
    bool vtblOk = imageBase && customizerVtablePtr > imageBase;
    if (!zoneOk && !vtblOk) {
        LOG_DIAG("UpdateCapturedSpawnRvasIfChanged: implausible pointer(s) (zoneNameObjectPtr=0x%llX "
                 "[%s] customizerVtablePtr=0x%llX [%s] imageBase=0x%llX) — skipping this observation",
                 (unsigned long long)zoneNameObjectPtr, zoneOk ? "ok" : "REJECTED",
                 (unsigned long long)customizerVtablePtr, vtblOk ? "ok" : "REJECTED",
                 (unsigned long long)imageBase);
        return;
    }

    // Each field updates independently now — a bad reading of ONE doesn't
    // block a good reading of the OTHER from being captured (this used to
    // require both plausible before either would update).
    if (zoneOk) {
        g_capturedZoneNameObjectPtr = zoneNameObjectPtr; // session-local, not persisted
        g_capturedZoneNameValid = true;
    } else {
        LOG_DIAG("UpdateCapturedSpawnRvasIfChanged: zoneNameObjectPtr=0x%llX implausible — "
                 "keeping previous captured value (valid=%d)",
                 (unsigned long long)zoneNameObjectPtr, (int)g_capturedZoneNameValid);
    }

    if (vtblOk) {
        uint64_t vtblRva = customizerVtablePtr - imageBase;
        bool vtblChanged = !g_capturedCustomizerVtableValid || vtblRva != g_capturedCustomizerVtableRva;
        g_capturedCustomizerVtableRva = vtblRva;
        g_capturedCustomizerVtableValid = true;
        // Only the vtable RVA is meaningful to persist — the ZoneName pointer is
        // per-process and would just be stale, wrong data on the next launch.
        if (vtblChanged) {
            SaveCapturedSpawnRvas(g_cfg.paDir);
        }
    }
}

// Called ONCE from mod_main.cpp's
// startup sequence, after resolving convStringToTextFuncObj + a live context
// object (see mod_main.cpp's own call site comment for the full mechanism:
// this calls the real UKismetTextLibrary::Conv_StringToText via ProcessEvent
// with an empty FString, and takes the real, engine-constructed FText it
// returns). Unlike UpdateCapturedSpawnRvasIfChanged (which only trusts a
// pointer it saw a hook observe from a genuine live call), this is trusted
// directly — the pointer came from the real engine function that produces
// FText objects, not a guess — but still runs through the same
// IsPlausibleHeapPointer floor as a basic sanity check against a
// misinterpreted return-value layout.
void SeedZoneNameObjectPtr(uintptr_t zoneNameObjectPtr)
{
    if (!IsPlausibleHeapPointer(zoneNameObjectPtr)) {
        LOG_WARN("SeedZoneNameObjectPtr: rejecting implausible pointer 0x%llX from "
                 "Conv_StringToText — startup seed failed, falling back to needing a "
                 "live spawn observed this session before ZoneName has real data",
                 (unsigned long long)zoneNameObjectPtr);
        return;
    }
    g_capturedZoneNameObjectPtr = zoneNameObjectPtr;
    g_capturedZoneNameValid = true;
    LOG_DIAG("SeedZoneNameObjectPtr: seeded ZoneName from Conv_StringToText at startup — "
              "zoneNameObjectPtr=0x%llX (no live spawn needed before this is usable)",
              (unsigned long long)zoneNameObjectPtr);
}

// Actually CALLS the real
// UKismetTextLibrary::Conv_StringToText(const FString& InString) -> FText
// via ProcessEvent, with InString = empty, then feeds the returned FText's
// Object pointer into SeedZoneNameObjectPtr above. Called once from
// mod_main.cpp's startup sequence, after both the offset scan (needs
// convStringToTextFuncObj + a live context object) and ProcessEvent's own
// RVA are available.
//
// Params-buffer ABI: FString param at offset 0x00 (16 bytes: Data ptr, Num,
// Max — matches WriteFStringW/UE_FString's own layout used throughout
// mod_dino_apply.cpp), FText return value at offset 0x10 (16 bytes: Object
// ptr, ReferenceController ptr) — same "return value starts right after the
// params" convention already confirmed for StringToPlayerData/
// GetCharacterData (see mod_dino_apply.cpp's BuildPlayerDataViaStringToPlayerData
// comment for that precedent). An empty FString needs no heap allocation at
// all — WriteFStringW's own empty-string branch just zeroes Data/Num/Max, so
// there's nothing to leak or clean up on the input side.
//
// `contextObj` doesn't need to be a UKismetTextLibrary CDO — Conv_TextToString
// (mod_chat_hook.cpp's ReadFTextAsString) already established that an
// arbitrary, unrelated live UObject* works fine as ProcessEvent's context for
// these pure library functions, which don't touch `this`. Reuses
// g_scanResults.saveManagerCDO here, since that's already resolved and
// guaranteed alive by the time this runs (same CDO several other calls in
// this project already depend on).
//
// SEH-guarded the same way as CallProcessEvent_SEH elsewhere in this project
// (bare __try/__except, no C++ objects needing unwind inside the guarded
// block) — a fault here just means the startup seed didn't take, and
// everything falls back to the pre-existing "wait for a live spawn" behavior
// via g_capturedZoneNameValid staying false.
namespace {
    typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

    struct ConvStringToTextParams {
        wchar_t* InData;  // FString param, empty here: nullptr/0/0
        int32_t  InNum;
        int32_t  InMax;
        uint64_t RetObjectPtr;            // FText return value — Object pointer half
        uint64_t RetReferenceControllerPtr; // FText return value — ReferenceController half
    };

    __declspec(noinline) bool CallConvStringToText_SEH(ProcessEventFn pe, void* obj, void* func,
        ConvStringToTextParams* params)
    {
        __try {
            pe(obj, func, params);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
}

void SeedZoneNameObjectPtrFromEngine()
{
    if (!g_scanResults.convStringToTextFuncObj || !g_scanResults.saveManagerCDO) {
        LOG_WARN("SeedZoneNameObjectPtrFromEngine: Conv_StringToText UFunction and/or SaveManager "
                 "CDO not resolved this session — skipping startup seed, ZoneName will need a live "
                 "spawn observed this session instead (pre-existing fallback behavior)");
        return;
    }
    if (!ETUM::g_cfg.offsets.rva_ProcessEvent) {
        LOG_WARN("SeedZoneNameObjectPtrFromEngine: ProcessEvent RVA not configured — skipping "
                 "startup seed");
        return;
    }

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<ProcessEventFn>(imageBase + ETUM::g_cfg.offsets.rva_ProcessEvent);

    ConvStringToTextParams params{}; // zero-initialized — empty FString param, zeroed return slot
    bool ok = CallConvStringToText_SEH(pe, reinterpret_cast<void*>(g_scanResults.saveManagerCDO),
        reinterpret_cast<void*>(g_scanResults.convStringToTextFuncObj), &params);
    if (!ok) {
        LOG_WARN("SeedZoneNameObjectPtrFromEngine: SEH fault calling Conv_StringToText via "
                 "ProcessEvent (params struct layout may not match this build) — skipping startup "
                 "seed, ZoneName will need a live spawn observed this session instead");
        return;
    }

    LOG_DIAG("SeedZoneNameObjectPtrFromEngine: Conv_StringToText returned Object=0x%llX "
              "ReferenceController=0x%llX", (unsigned long long)params.RetObjectPtr,
              (unsigned long long)params.RetReferenceControllerPtr);
    if (!params.RetObjectPtr) {
        LOG_WARN("SeedZoneNameObjectPtrFromEngine: Conv_StringToText returned a null Object "
                 "pointer — unexpected (every prior live observation had a real pointer here); "
                 "skipping seed, falling back to needing a live spawn this session");
        return;
    }
    SeedZoneNameObjectPtr(static_cast<uintptr_t>(params.RetObjectPtr));
}

bool LoadCapturedSpawnRvas(const std::wstring& paDir)
{
    std::wstring path = SpawnCaptureFilePath(paDir);
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        LOG_DIAG("LoadCapturedSpawnRvas: no cache file at %ls yet (expected on a server's first "
                 "run, or before the first hook capture in a fresh install) — not an error",
                 path.c_str());
        return false;
    }

    char buf[512] = {};
    DWORD readBytes = 0;
    bool ok = ReadFile(hFile, buf, sizeof(buf) - 1, &readBytes, nullptr) != FALSE;
    CloseHandle(hFile);
    if (!ok || readBytes == 0) {
        LOG_WARN("LoadCapturedSpawnRvas: failed to read %ls", path.c_str());
        return false;
    }
    std::string content(buf, readBytes);

    // Look for "customizerVtableRva":"0x..." — exact, known key name this
    // same code writes; not a general parser. NOTE: this file no longer
    // stores zoneNameObjectRva (see the globals' own "CORRECTION" comment
    // above) — an old cache file from before this fix may still have that
    // key present; it's simply ignored if so, not an error.
    auto extractHex = [&](const char* key) -> uint64_t {
        std::string needle = std::string("\"") + key + "\":\"0x";
        size_t pos = content.find(needle);
        if (pos == std::string::npos) return 0;
        pos += needle.size();
        size_t end = content.find('"', pos);
        if (end == std::string::npos) return 0;
        std::string hex = content.substr(pos, end - pos);
        return static_cast<uint64_t>(std::strtoull(hex.c_str(), nullptr, 16));
    };

    uint64_t vtblRva = extractHex("customizerVtableRva");
    if (!vtblRva) {
        LOG_WARN("LoadCapturedSpawnRvas: %ls exists but couldn't parse customizerVtableRva "
                 "(vtblRva=0x%llX) — treating as no cache", path.c_str(),
                 (unsigned long long)vtblRva);
        return false;
    }

    g_capturedCustomizerVtableRva = vtblRva;
    g_capturedCustomizerVtableValid = true;
    // g_capturedZoneNameObjectPtr is intentionally NOT loaded here — it's a
    // session-local heap pointer only (see globals' own comment). It gets
    // its own independent validity flag (g_capturedZoneNameValid), set
    // either by a live hook observation, or — since this session — by
    // SeedZoneNameObjectPtr() at startup via UKismetTextLibrary::
    // Conv_StringToText (mod_main.cpp), so it no longer has to wait on a
    // live spawn at all on a healthy startup.
    LOG_DIAG("LoadCapturedSpawnRvas: loaded from %ls — customizerVtableRva=0x%llX "
              "(available immediately this session, before any hook has fired)",
              path.c_str(), (unsigned long long)vtblRva);
    return true;
}

bool SaveCapturedSpawnRvas(const std::wstring& paDir)
{
    std::wstring path = SpawnCaptureFilePath(paDir);
    std::wstring tmp = path + L".tmp";

    // Belt-and-suspenders: data\misc\ is normally already created by
    // loadCompanionConfig (mod_companion_config.cpp) well before this can
    // run, but CreateDirectoryW is idempotent and cheap, so guard against
    // init-order changes rather than assume it. Only the leaf needs
    // creating explicitly — paDir\data\ is created earlier still, by
    // mod_config.cpp's loadConfig().
    CreateDirectoryW((paDir + L"\\data\\misc").c_str(), nullptr);

    char content[256];
    sprintf_s(content, sizeof(content),
        "{\"customizerVtableRva\":\"0x%llX\"}\n",
        (unsigned long long)g_capturedCustomizerVtableRva);
    size_t contentLen = strlen(content);

    HANDLE hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        LOG_WARN("SaveCapturedSpawnRvas: failed to open %ls for write", tmp.c_str());
        return false;
    }
    DWORD written = 0;
    bool ok = WriteFile(hFile, content, (DWORD)contentLen, &written, nullptr) != FALSE;
    CloseHandle(hFile);
    if (!ok || written != (DWORD)contentLen) {
        DeleteFileW(tmp.c_str());
        LOG_WARN("SaveCapturedSpawnRvas: failed to write %ls", tmp.c_str());
        return false;
    }

    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        LOG_WARN("SaveCapturedSpawnRvas: MoveFileExW %ls -> %ls failed (GetLastError=%lu)",
                 tmp.c_str(), path.c_str(), GetLastError());
        return false;
    }
    LOG_DIAG("SaveCapturedSpawnRvas: persisted to %ls — customizerVtableRva=0x%llX "
              "(zoneNameObjectPtr is session-local only, not persisted — see this file's "
              "own CORRECTION comment on the globals)", path.c_str(),
              (unsigned long long)g_capturedCustomizerVtableRva);
    return true;
}

// g_originalGetCharacterData REMOVED — hooking this never fires (confirmed
// by live testing: the engine's internal save cycle calls the real C++
// implementation directly, bypassing reflected UFunction dispatch). Pivoted
// to calling it via ProcessEvent instead — see mod_dino_restore.cpp.

// Tracks which native body address each hook was installed at, so
// UninstallHooks() can call MH_DisableHook/MH_RemoveHook on the correct
// addresses rather than relying on MH_ALL_HOOKS (which is also fine, but
// being explicit here makes partial-install failure cases easier to reason
// about and log).
static uintptr_t s_addrSetAdminCred       = 0;
// Replaces the old single s_addrChatHook — each hook now has its own
// independent address for logging/uninstall purposes.
static uintptr_t s_addrUpdateChatHook = 0;
static uintptr_t s_addrGetChatMessageHook = 0;
static uintptr_t s_addrK2OnLogout         = 0;   // best-effort/exploratory
static uintptr_t s_addrRequestRespawn     = 0;   // diagnostic-only
static uintptr_t s_addrAddSpawnRequest    = 0;   // diagnostic-only
static uintptr_t s_addrApplyDamage        = 0;

// ── Game-thread call queue ─────────────────────────────────────────────────────
// Originally drained inside HookedProcessEvent (game thread). ProcessEvent
// never fires on this engine fork, so HeartbeatThread now drains this queue
// directly on its own 15-second cycle (see mod_heartbeat.cpp). The lambdas
// only perform direct memory reads (re-validating a stored controller
// pointer), so there is no actual requirement that they run on any
// particular "game thread" — they never call a UFunction.

static std::mutex                                    s_callQueueMtx;
static std::vector<std::function<void(void*)>>       s_callQueue;

void EnqueueGameThreadCall(std::function<void(void* unused)> fn)
{
    std::lock_guard<std::mutex> lk(s_callQueueMtx);
    s_callQueue.push_back(std::move(fn));
}

// Called from HeartbeatThread: queue a controller-address re-validation check.
void QueuePresenceEviction(const std::wstring& steamId)
{
    std::wstring sid = steamId; // capture by value
    EnqueueGameThreadCall([sid](void* /*unused*/) {
        // Re-validate the stored controller address by re-reading its SteamId
        // field directly. If the address is stale (actor freed/reused),
        // safeRead either fails outright or returns a different SteamId.
        auto rec = g_presence.findBySteamId(sid);
        if (!rec.has_value()) return; // already evicted

        uintptr_t ctrl = rec->controllerAddr;
        if (!ctrl) {
            LOG_DIAG("[QueuePresenceEviction] No controllerAddr for %ls — skipping", sid.c_str());
            return;
        }

        std::wstring liveSteam = mem::readFStringW(ctrl + g_cfg.offsets.ti_SteamId);
        if (liveSteam == sid) {
            g_presence.refreshController(sid, ctrl);
            LOG_VERBOSE("[QueuePresenceEviction] %ls still valid", sid.c_str());
        } else {
            // This speculative re-validation path is a fallback, not
            // the primary disconnect signal (that's the log watcher / future
            // K2_OnLogout hook — see evictNow() callers in mod_main.cpp). It
            // should normally never fire in practice, since evictNow() from
            // those faster signals will have already removed the record
            // before this 15-second re-check gets to it. Route through the
            // same single evictNow() entry point rather than duplicating
            // teardown here — this also guarantees the "<player> left" BASIC
            // line still only fires once even if this path races a faster one.
            LOG_DIAG("[QueuePresenceEviction] %ls stale (got '%ls') — evicting",
                      sid.c_str(), liveSteam.c_str());
            g_presence.evictNow(sid, "heartbeat_revalidate", false);
        }
    });
}

// [DIAG] Tracks drain cadence/depth so you can confirm the queue is being
// pumped at the rate you expect, rather than backing up silently.
namespace {
    uint64_t s_lastDrainMs = 0;
    int      s_drainCallCount = 0;
}

void DrainUFunctionCallQueue(void* /*unused*/)
{
    if (s_callQueue.empty()) return; // fast-path — no lock needed for the check

    std::vector<std::function<void(void*)>> local;
    {
        std::lock_guard<std::mutex> lk(s_callQueueMtx);
        if (s_callQueue.empty()) return;
        local.swap(s_callQueue);
    }

    uint64_t now = GetTickCount64();
    uint64_t sinceLastDrainMs = s_lastDrainMs ? (now - s_lastDrainMs) : 0;
    s_lastDrainMs = now;
    s_drainCallCount += (int)local.size();

    LOG_VERBOSE("[DrainQueue] draining %zu queued call(s) — %llums since last "
        "drain, %d total calls drained since process start",
        local.size(), (unsigned long long)sinceLastDrainMs, s_drainCallCount);

    for (auto& fn : local)
        fn(nullptr);
}

// ============================================================================
// IP-LINKING DIAGNOSTIC — DumpNetConnectionWindow
// ============================================================================
//
// Purpose: requires disambiguating "wrong field, same
// struct" from "wrong struct entirely" BEFORE writing a fix. This function
// is that diagnostic. It does NOT feed into any live linking decision — it
// only logs candidates for a human to read and report back.
//
// Method: walk NetConnection object memory in 8-byte steps from +0x00 to
// +0x400 (comfortably covers UNetConnection's own fields plus headroom into
// whatever the EOS subclasses — URedpointEOSNetConnection /
// URedpointEOSIpNetConnection, confirmed no new REFLECTED properties per
// but that doesn't rule out
// non-reflected/native-only fields — might add). At every offset, attempt to
// interpret the 16 bytes there as an FString overlay (wchar_t* Data +0x00,
// int32 Num +0x08, int32 Max +0x0C) exactly the way the existing +0xA8
// [IPDebug] trace block already does for that one fixed offset — this is
// the same technique, just repeated at every step instead of once.
//
// A candidate is only logged if it passes basic FString sanity (Data
// non-null and readable, 1 < Num <= 64, Max >= Num) — this filters out the
// overwhelming majority of the object's raw bytes, which won't happen to
// look like a valid (pointer, length, capacity) triple by chance. Every
// surviving candidate's decoded string is logged, and separately flagged if
// it passes mem::isPlausibleIpString() (dotted-decimal / colon-hex shaped).
//
// Rate-limited to once per 5 seconds per call site (this fires from inside
// HookedSetAdminCred, which itself fires on every connect + ~7-8 min
// heartbeat burst per player — without rate limiting this would repeat the
// same ~130-offset scan on every single heartbeat).

static void DumpNetConnectionWindow(uintptr_t netConn, const std::wstring& steamId)
{
    if (ETUM::log::g_debugLevel < 4) return;   // TRACE or above only
    if (!netConn) return;

    static uint64_t s_lastDumpMs = 0;
    uint64_t now = GetTickCount64();
    if (now - s_lastDumpMs < 5000ULL) return;  // this is a ~130-offset scan; rate-limit it
    s_lastDumpMs = now;

    LOG_TRACE("[NetConnScan] %ls netConn=0x%llX -- scanning +0x000..+0x400 "
              "for FString-shaped fields (Bug 2 diagnostic)",
              steamId.c_str(), (unsigned long long)netConn);

    int candidatesFound = 0;
    int ipShapedFound   = 0;

    for (uintptr_t off = 0x000; off <= 0x400; off += 0x08)
    {
        wchar_t* dataPtr = nullptr;
        int32_t  num     = 0;
        int32_t  maxN    = 0;

        bool okPtr = mem::safeRead(netConn + off,        dataPtr);
        bool okNum = mem::safeRead(netConn + off + 0x08, num);
        bool okMax = mem::safeRead(netConn + off + 0x0C, maxN);

        if (!okPtr || !okNum || !okMax) continue;
        if (!dataPtr)                    continue;

        // Sane FString shape: Num includes null terminator (so > 1 for any
        // non-empty string), capped at 64 (RemoteAddr-style strings are
        // short — "255.255.255.255:65535" is 22 chars; 64 gives generous
        // headroom without matching arbitrary long unrelated strings), and
        // Max must be >= Num for a real TArray-backed FString.
        if (num <= 1 || num > 64) continue;
        if (maxN < num)           continue;

        size_t byteLen = (size_t)num * sizeof(wchar_t);
        if (!mem::safeReadBytes(reinterpret_cast<uintptr_t>(dataPtr), byteLen))
            continue;

        // Decode to narrow (fields we care about here are ASCII: IPs, short
        // engine identifier strings like "unreal").
        std::string narrow;
        narrow.reserve((size_t)num);
        bool allPrintableAscii = true;
        for (int i = 0; i < num - 1; ++i)
        {
            wchar_t wc = dataPtr[i];
            if (wc < 0x20 || wc > 0x7E) { allPrintableAscii = false; }
            narrow.push_back((char)(wc & 0x7F));
        }
        if (!allPrintableAscii)
        {
            // Still log it — a non-ASCII "FString-shaped" hit at this offset
            // might just be a different kind of field entirely (e.g. an
            // FName-adjacent structure that happens to pass the shape check)
            // rather than a real string. Flag it as such rather than hiding it.
            LOG_TRACE("[NetConnScan]   netConn+0x%03X: Num=%d Max=%d (non-ASCII/binary content, "
                      "likely a false-positive shape match, not a real FString)",
                      (unsigned)off, num, maxN);
            continue;
        }

        ++candidatesFound;
        bool looksLikeIp = mem::isPlausibleIpString(narrow);
        if (looksLikeIp) ++ipShapedFound;

        LOG_TRACE("[NetConnScan]   netConn+0x%03X: Num=%d Max=%d \"%s\"%s",
                  (unsigned)off, num, maxN, narrow.c_str(),
                  looksLikeIp ? "  <-- IP-SHAPED CANDIDATE (report this offset)" : "");
    }

    LOG_TRACE("[NetConnScan] %ls scan complete — %d FString-shaped candidate(s), "
              "%d IP-shaped", steamId.c_str(), candidatesFound, ipShapedFound);

    if (ipShapedFound == 0)
    {
        // Explanation B (wrong class entirely) becomes
        // more likely the more of this range comes back with zero IP-shaped
        // hits — worth surfacing at WARN (always emits) the first time this
        // happens so it isn't buried in a TRACE-only log nobody reads unless
        // they already suspect a problem.
        LOG_WARN("[NetConnScan] %ls: no IP-shaped FString found anywhere in "
                 "netConn+0x000..+0x400 — the RemoteAddr field may live "
                 "outside this range, on a different object entirely (for "
                 "example a different class), or accessible only via "
                 "a native accessor function rather than a raw field.",
                 steamId.c_str());
    }
}

// ── HookedSetAdminCred ────────────────────────────────────────────────────────
// PRIMARY hook. Native body of /Script/TheIsle.TIPlayerController:SetAdminCred,
// hooked directly via MinHook at its UFunction+0xD8 address. Confirmed firing
// live:
//   context = 0x2018947AAB0, FFrame = 0xD4B1D7C100, Locals = 0x2014392D9B1
//   bIsAdminCred bytes 00 80 C9 3D -> FALSE, SteamId = 76561198000000000
void __fastcall HookedSetAdminCred(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. Every native-body
    // hook in this file calls this, not just one: the first attempt drained
    // only from HookedAddSpawnRequest, which turned out never to fire on a
    // live server (confirmed — the pump's own drain log never
    // appeared while notifications were queueing up fine), so nothing queued
    // ever ran. Draining from every hook means the pump works as long as ANY
    // of them fires, instead of depending on one specific hook. Cheap when
    // idle: an empty queue is one mutex lock and an early return.
    ETUM::DrainGameThreadWork();

    if (!context || !fframe) {
        LOG_WARN("[SetAdminCred] Called with null context=0x%llX fframe=0x%llX — skipping",
            (unsigned long long)(uintptr_t)context,
            (unsigned long long)(uintptr_t)fframe);
        if (g_originalSetAdminCred)
            g_originalSetAdminCred(context, fframe, result);
        return;
    }

    uintptr_t ctrl = reinterpret_cast<uintptr_t>(context);

    // ── Step A: bIsAdminCred from FFrame->Locals+0x00 ─────────────────────────
    // FFrame->Locals pointer lives at fframe+0x28  (confirmed live, see
    // "FFrame Layout" section).
    uintptr_t locals = 0;
    bool bIsAdmin = false;
    if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
        mem::safeRead(locals, bIsAdmin); // bIsAdminCred is the first (and only) param
    }
    else {
        LOG_WARN("[SetAdminCred] FFrame->Locals unreadable at fframe+0x28  (fframe=0x%llX)",
            (unsigned long long)(uintptr_t)fframe);
    }
    // [Logging rework] This hook fires on every connect AND every
    // ~7-8 minute heartbeat burst per player — exactly the "fires more than
    // once" case that must not be BASIC. Internal step trace -> DIAG; the
    // single resulting "connected" event is emitted once below, gated on
    // isNew, not here.
    LOG_DIAG("[SetAdminCred] ENTER ctrl=0x%llX bIsAdminCred=%d",
        (unsigned long long)ctrl, (int)bIsAdmin);

    // ── Step B: SteamId FString at controller+0x780 — read directly ──────────
    // No GetSteamId() UFunction call. context+0x780 is confirmed sufficient
    // and avoids any need for game-thread UFunction dispatch.
    std::wstring steamId = mem::readFStringW(ctrl + g_cfg.offsets.ti_SteamId);
    LOG_DIAG("[SetAdminCred] SteamId read: '%ls' (offset=0x%X)",
        steamId.c_str(), g_cfg.offsets.ti_SteamId);

    if (!mem::isValidSteamId(steamId)) {
        LOG_WARN("[SetAdminCred] Invalid SteamId '%ls' — skipping", steamId.c_str());
        if (g_originalSetAdminCred)
            g_originalSetAdminCred(context, fframe, result);
        return;
    }
    LOG_DIAG("[SetAdminCred] SteamId validated: %ls", steamId.c_str());



    // ── Step C: Display name from PlayerState ─────────────────────────────────
    std::wstring displayName;
    {
        uintptr_t psAddr = 0;
        if (mem::safeRead(ctrl + g_cfg.offsets.ctrl_PlayerState, psAddr) && psAddr) {
            displayName = mem::readFStringW(psAddr + g_cfg.offsets.ps_PlayerNameData);
            LOG_DIAG("[SetAdminCred] DisplayName from PlayerState: '%ls'", displayName.c_str());
        }
        else {
            LOG_DIAG("[SetAdminCred] PlayerState null or unreadable at ctrl+0x%X — "
                "using SteamId as display name", g_cfg.offsets.ctrl_PlayerState);
            displayName = steamId;
        }
    }

    // ── Step D: IP address from NetConnection ─────────────────────────────────
    std::string ipStr;
    {
        uintptr_t netConn = 0;
        if (mem::safeRead(ctrl + g_cfg.offsets.ti_NetConnection, netConn) && netConn) {

            // Wide diagnostic scan — TRACE-gated, rate-limited, and
            // completely independent of the actual read below. Run with
            // debug_level=4 and connect a real player; grep the resulting
            // log for "IP-SHAPED CANDIDATE" to find the corrected offset.
            DumpNetConnectionWindow(netConn, steamId);

            // ── TRACE: verify the NetConnection pointer field itself ─────────
            if (ETUM::log::g_debugLevel >= 4) {
                char netConnWindow[256] = {};
                mem::hexDumpWindow(ctrl + g_cfg.offsets.ti_NetConnection, 16, 16,
                    netConnWindow, sizeof(netConnWindow));
                LOG_TRACE("[SetAdminCred][IPDebug] ctrl+0x%X (NetConnection field) "
                    "netConn=0x%llX window[-16..+16]: %s",
                    g_cfg.offsets.ti_NetConnection,
                    (unsigned long long)netConn, netConnWindow);
            }

            uintptr_t remoteAddrField = netConn + g_cfg.offsets.netconn_RemoteAddr;

            // ── TRACE: raw bytes around the RemoteAddr FString field ─────────
            if (ETUM::log::g_debugLevel >= 4) {
                char fieldWindow[384] = {};
                mem::hexDumpWindow(remoteAddrField, 16, 32, fieldWindow, sizeof(fieldWindow));
                LOG_TRACE("[SetAdminCred][IPDebug] netConn+0x%X (RemoteAddr field) "
                    "fieldAddr=0x%llX window[-16..+32]: %s",
                    g_cfg.offsets.netconn_RemoteAddr,
                    (unsigned long long)remoteAddrField, fieldWindow);

                // Interpret the field as an FString overlay and log each part
                // individually, so a wrong offset shows up as an obviously
                // garbage Num/Max rather than just a wrong final string.
                wchar_t* dataPtr = nullptr;
                int32_t  num = 0, maxN = 0;
                bool okPtr = mem::safeRead(remoteAddrField, dataPtr);
                bool okNum = mem::safeRead(remoteAddrField + 0x08, num);
                bool okMax = mem::safeRead(remoteAddrField + 0x0C, maxN);
                LOG_TRACE("[SetAdminCred][IPDebug] FString overlay: "
                    "Data=0x%llX(ok=%d) Num=%d(ok=%d) Max=%d(ok=%d)",
                    (unsigned long long)(uintptr_t)dataPtr, (int)okPtr,
                    num, (int)okNum, maxN, (int)okMax);

                if (okPtr && dataPtr && okNum && num > 0 && num < 128) {
                    char strDump[512] = {};
                    size_t pos = 0;
                    for (int i = 0; i < num && pos + 5 < sizeof(strDump); ++i) {
                        wchar_t wc = 0;
                        bool ok = mem::safeRead(
                            reinterpret_cast<uintptr_t>(dataPtr) + (uintptr_t)i * sizeof(wchar_t), wc);
                        int n = _snprintf_s(strDump + pos, sizeof(strDump) - pos, _TRUNCATE,
                            ok ? "%04X " : "???? ", (unsigned)wc);
                        if (n > 0) pos += (size_t)n;
                    }
                    LOG_TRACE("[SetAdminCred][IPDebug] string char codes (UTF-16): %s", strDump);
                }
            }

            std::wstring remoteAddrW = mem::readFStringW(remoteAddrField);
            if (!remoteAddrW.empty()) {
                ipStr.reserve(remoteAddrW.size());
                for (wchar_t c : remoteAddrW) ipStr.push_back((char)(c & 0x7F));
                auto colon = ipStr.rfind(':');
                if (colon != std::string::npos) ipStr = ipStr.substr(0, colon);
            }

            // NetConnection::RemoteAddr has been observed to read back
            // the literal string "unreal" on this build (not just an empty/
            // malformed value) — treat that, and anything else that doesn't
            // look like a real IPv4/IPv6 address, as "no IP available" rather
            // than attempting to link with garbage. Downstream (PresenceRegistry)
            // falls back to the Mumble-username==SteamID64 linking method for
            // any player whose ip ends up empty here.
            //
            // This guard is exactly what caught the "unreal" bug in
            // the first place and stays in place even after the offset is
            // corrected, so that
            // isPlausibleIpString() stays as a permanent safety net.
            if (!ipStr.empty() && !mem::isPlausibleIpString(ipStr)) {
                LOG_WARN("[SetAdminCred] NetConnection::RemoteAddr read back "
                    "implausible value '%s' — treating as no-IP (username "
                    "fallback linking will be used for this connection)",
                    ipStr.c_str());
                ipStr.clear();
            }

            LOG_DIAG("[SetAdminCred] IP from NetConnection: '%s'", ipStr.c_str());
        }
        else {
            LOG_DIAG("[SetAdminCred] NetConnection null at ctrl+0x%X",
                g_cfg.offsets.ti_NetConnection);
        }

        // ── — companion-owned admin determination (independent of bIsAdminCred) ──
        bool companionIsAdmin = ETUM::companion::g_companionAdmins.IsAdmin(steamId);
        ETUM::companion::g_companionAdminStatus.Set(steamId, companionIsAdmin);

        // ── [RCON/Bans] Ban enforcement backstop ──────────────────────────────────
        // Runs on EVERY fire of this hook (connect + the ~7-8 min heartbeat
        // burst), not just isNew — cheap in-memory map lookup, and it's
        // what catches a player who was banned WHILE already connected
        // (the ban command itself already kicks them immediately too, via
        // handleAdminRconBanPlayer's direct RCON call — this is purely the
        // "banned player tries to reconnect, or a ban's kick was missed"
        // safety net). QueueAsyncKick dispatches the actual RCON socket
        // I/O to a worker thread — never call RconClient directly from
        // this hook, it runs on the game thread.
        //
        // Gated on the Bans feature — an operator who
        // disables it wants the ban list to stop being enforced outright,
        // not just stop being manageable from the admin panel (managing it
        // still works either way; RCON commands for bans aren't behind
        // this feature — only the mod's OWN enforcement of its own list is).
        if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Bans)) {
            std::string banReason;
            if (ETUM::companion::g_companionBans.IsBanned(steamId, banReason)) {
                LOG_WARN("[SetAdminCred] %ls is BANNED (%s) — queuing RCON kick",
                    steamId.c_str(), banReason.c_str());
                ETUM::companion::g_companionBans.QueueAsyncKick(steamId, banReason);
            }
        }

        // ── — self-resolving IP mismatch marker ─────────────────────────────
        // A normal, successful GAME connection from a new IP is exactly the
        // confirming event requires. No-op if nothing was pending.
        if (!ipStr.empty()) {
            ETUM::companion::g_companionCredentials.ResolveIfPending(
                steamId, ipStr, ETUM::companion::g_companionCfg.suspiciousActivityLogPath);
        }

        // ── Step E: Presence registry ─────────────────────────────────────────────
        ConnectInfo ci;
        ci.steamId64 = steamId;
        ci.displayName = displayName;
        ci.controllerAddr = ctrl;
        ci.ip = ipStr;
        ci.isAdminCred = bIsAdmin;

        bool isNew = g_presence.onConnect(ci);
        LOG_DIAG("[SetAdminCred] Presence updated — %ls ('%ls') ip='%s' admin=%d isNew=%d",
            steamId.c_str(), displayName.c_str(), ipStr.c_str(),
            (int)bIsAdmin, (int)isNew);

        // ── Step F: Player store notification ─────────────────────────────────────
        // [Logging rework] The ONE BASIC line for this whole connect
        // event, gated on isNew so it fires exactly once per real connect,
        // never on the repeat ~7-8 min heartbeat bursts of this same hook.
        if (isNew) {
            g_playerStore.onConnect(steamId, displayName, companionIsAdmin);
            std::wstring display = displayName.empty() ? steamId : displayName;
            LOG_BASIC("%ls connected", display.c_str());

            // Stamp the real connect moment for playtime
            // tracking — see mod_companion_points.h's NotifyPlayerConnected
            // for why this matters (it's what lets PlaytimeAccrualThread
            // measure real elapsed time from the ACTUAL connect instant
            // instead of lazily discovering the player on its next tick).
            ETUM::companion::g_playtimeAccrual.NotifyPlayerConnected(steamId);
        }

        LOG_DIAG("[SetAdminCred] EXIT %ls — complete", steamId.c_str());

        // Always call through to the original native body.
        if (g_originalSetAdminCred)
            g_originalSetAdminCred(context, fframe, result);
    }
}
// ── HookedUpdateChat ──────────────────────────────────────────────────────────
// Native body of /Script/TheIsle.TIPlayerController:UpdateChat, hooked
// directly via MinHook (same method as SetAdminCred). context = SENDER's
// ATIPlayerController*. FFrame->Locals overlays UpdateChatParms (see
// mod_chat_hook.h). [CAUTION] Intercept/read only — never construct a call
// INTO this function from mod code; prior testing showed calling UpdateChat
// to SEND a message can crash the server. Hooking it to
// intercept is a different operation and has not shown the same instability.
void __fastcall HookedUpdateChat(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. Every native-body
    // hook in this file calls this, not just one: the first attempt drained
    // only from HookedAddSpawnRequest, which turned out never to fire on a
    // live server (confirmed — the pump's own drain log never
    // appeared while notifications were queueing up fine), so nothing queued
    // ever ran. Draining from every hook means the pump works as long as ANY
    // of them fires, instead of depending on one specific hook. Cheap when
    // idle: an empty queue is one mutex lock and an early return.
    ETUM::DrainGameThreadWork();

    if (context && fframe) {
        uintptr_t locals = 0;
        if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
            // OnUpdateChat() expects (self, parms) where parms overlays
            // UpdateChatParms — Locals is exactly that overlay.
            OnUpdateChat(context, reinterpret_cast<void*>(locals));
        } else {
            LOG_DIAG("[UpdateChat] FFrame->Locals unreadable at fframe+0x28");
        }
    }

    if (g_originalUpdateChat)
        g_originalUpdateChat(context, fframe, result);
}

// ── HookedGetChatMessage ──────────────────────────────────────────────────────
// Native body of /Script/TheIsle.TIPlayerController:GetChatMessage, hooked
// directly via MinHook. context = RECEIVING ATIPlayerController*. Confirmed
// crash-free as the safe fallback chat hook.
void __fastcall HookedGetChatMessage(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. Every native-body
    // hook in this file calls this, not just one: the first attempt drained
    // only from HookedAddSpawnRequest, which turned out never to fire on a
    // live server (confirmed — the pump's own drain log never
    // appeared while notifications were queueing up fine), so nothing queued
    // ever ran. Draining from every hook means the pump works as long as ANY
    // of them fires, instead of depending on one specific hook. Cheap when
    // idle: an empty queue is one mutex lock and an early return.
    ETUM::DrainGameThreadWork();

    if (context && fframe) {
        uintptr_t locals = 0;
        if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
            OnGetChatMessage(context, reinterpret_cast<void*>(locals));
        } else {
            LOG_DIAG("[GetChatMessage] FFrame->Locals unreadable at fframe+0x28");
        }
    }

    if (g_originalGetChatMessage)
        g_originalGetChatMessage(context, fframe, result);
}

// ServerUpdateCamera hooking/calling code — REMOVED. ETUM listener
// orientation is read directly from AController::ControlRotation in the
// position poll (mod_heartbeat.cpp); no camera-manager UFunction is hooked
// or called any more.

// ── HookedK2OnLogout ──────────────────────────────────────────────────────────
// No longer a disconnect signal of any kind — it used to
// call g_presence.evictNow() on whatever SteamID it read, but that was a
// real bug (see the comment inline below) that spuriously evicted real
// online players every tick once this hook was confirmed to fire every
// server tick rather than only at logout. This hook now exists solely to
// drain the game-thread pump (see mod_main.cpp's installer comment) — the
// [K2_OnLogout] LOG_WARN below is kept only as a liveness diagnostic, at
// WARN specifically so it's impossible to miss if this hook's firing
// behavior ever changes again.
void __fastcall HookedK2OnLogout(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. This is the
    // PRIMARY drain point — confirmed by live testing to fire every
    // server tick, unlike every other native-body hook in this file,
    // which only fires on its own triggering event (could be minutes away
    // for an idle player). K2_OnLogout's own original purpose (a
    // secondary disconnect signal) turned out functionally useless — the
    // log watcher already covers that — but the hook itself stayed wired
    // specifically because of this tick-rate property; see its
    // installer's own comment in mod_main.cpp. The other hooks (below,
    // and throughout this file) still drain too, as a redundant
    // safety net in case this one's install ever fails — cheap when
    // idle either way: an empty queue is one mutex lock and an early
    // return.
    ETUM::DrainGameThreadWork();

    if (context && fframe) {
        uintptr_t locals = 0;
        if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
            // Locals+0x00: AController* ExitingController (single param, 8-byte pointer)
            uintptr_t exitingCtrl = 0;
            if (mem::safeRead(locals, exitingCtrl) && exitingCtrl) {
                std::wstring steamId = mem::readFStringW(exitingCtrl + g_cfg.offsets.ti_SteamId);
                if (mem::isValidSteamId(steamId)) {
                    // REMOVED: g_presence.evictNow(steamId,
                    // "k2_onlogout", false) used to be called here,
                    // unconditionally, every time this branch was reached.
                    // That was a real bug, not just redundant-but-harmless:
                    // since the earlier fix confirmed this hook fires
                    // EVERY server tick rather than only at an actual
                    // logout, whatever AController happens to sit at
                    // Locals+0x00 on a normal tick is generally a real,
                    // still-connected player — not someone exiting — and
                    // evicting them from presence every tick broke every
                    // feature that reads g_presence.allSteamIds()/
                    // findBySteamId(): mod_heartbeat.cpp's position poll
                    // (map stopped updating), the skin-reapply-on-respawn
                    // feature (same per-tick online iteration), and
                    // mod_notifications.cpp's deferred ShowNotification
                    // drain (silently drops a queued notification if the
                    // steamId isn't in presence at drain time — hit
                    // one-shot notifications like prime-achieved hardest,
                    // since they never get a second chance).
                    //
                    // This hook's own comment already established that its
                    // disconnect-signal purpose is "functionally useless —
                    // the log watcher already covers that"; the log
                    // watcher (mod_main.cpp) and the TTL fallback
                    // (mod_heartbeat.cpp) are the real, reliable eviction
                    // paths and were never touched by this bug. This hook
                    // now exists ONLY to drain the pump (see the call
                    // above) — the rate-limited log line below stays as a
                    // liveness diagnostic, but nothing here mutates
                    // presence state any more.
                    static std::unordered_map<std::wstring, uint64_t> s_lastLoggedMs;
                    uint64_t now = GetTickCount64();
                    uint64_t& last = s_lastLoggedMs[steamId];
                    if (now - last >= 60000ULL) {
                        last = now;
                        LOG_WARN("[K2_OnLogout] FIRED for %ls — pump-drain liveness check only, "
                                 "no longer evicts presence (see this hook's own 2026-09-18 comment); "
                                 "rate-limited to 1/60s per steamId",
                                 steamId.c_str());
                    }
                }
                // The three "nothing interesting this
                // tick" DIAG lines that used to live in this else-chain
                // (unreadable Locals, null ExitingController, no valid
                // SteamId) were removed outright rather than rate-limited —
                // now that this hook fires every tick, that IS the
                // overwhelmingly common case, and none of those three
                // outcomes carry any information worth recording: they
                // don't distinguish one tick from another, and the pump
                // drain call above already proves on its own that this
                // hook is alive and firing.
            }
        }
    }

    if (g_originalK2OnLogout)
        g_originalK2OnLogout(context, fframe, result);
}

// [Diagnostic — "what's actually at that ZoneName pointer"] Dumps raw bytes
// at the live-captured zoneNameObjectPtr (FText's Object pointer, pointing
// at whatever ITextData implementation this build uses for its "empty text"
// singleton) plus a best-effort scan for an embedded readable string, so we
// can tell from the log alone whether this is worth hand-constructing a
// static replacement for, or whether it needs to stay a live capture.
//
// Deliberately NOT assuming any specific ITextData layout — every UE
// version/engine fork lays this out differently, and this project has no
// confirmed-safe source for this build's exact struct. Two independent,
// low-risk techniques instead:
//   1. Plain hex+ASCII dump of the object's own first bytes — good enough to
//      eyeball a vtable pointer, small ref-count ints, and any inline text.
//   2. A heuristic scan for an FString-shaped {Data ptr, Num, Max} field at
//      a few plausible offsets, since FString/FText content in UE is
//      UTF-16 — if the empty-text singleton has a cached display string
//      (even just an empty one, i.e. Data=null/Num=0), or a non-empty one
//      for some other ZoneName value, this may catch it directly. Reports
//      what it finds as a CANDIDATE, not a confirmed field.
// Both reads use mem::safeReadBytes (the same SEH-guarded helper used
// everywhere else in this file) — a bad/freed pointer here logs a clean
// "unreadable" rather than crashing the hook.
static void DumpZoneNameObjectContents(uintptr_t zoneNameObjectPtr)
{
    static uintptr_t s_lastDumped = 0;
    if (zoneNameObjectPtr == s_lastDumped) return; // only log once per distinct pointer value this session
    s_lastDumped = zoneNameObjectPtr;

    constexpr size_t kLen = 0x60;
    if (!mem::safeReadBytes(zoneNameObjectPtr, kLen)) {
        LOG_VERBOSE("[ZoneNameObjectDump] ptr=0x%llX -- UNREADABLE, skipping",
            (unsigned long long)zoneNameObjectPtr);
        return;
    }
    uint8_t buf[kLen] = {};
    std::memcpy(buf, reinterpret_cast<const void*>(zoneNameObjectPtr), kLen);

    LOG_VERBOSE("[ZoneNameObjectDump] contents at ptr=0x%llX (the object ZoneName's FText Object "
        "pointer refers to — layout unknown, raw dump for manual inspection):",
        (unsigned long long)zoneNameObjectPtr);
    for (size_t off = 0; off < kLen; off += 16) {
        char hex[16 * 3 + 1] = {};
        char ascii[17] = {};
        char* p = hex;
        for (size_t i = 0; i < 16 && (off + i) < kLen; ++i) {
            uint8_t b = buf[off + i];
            sprintf_s(p, 4, "%02X ", b);
            p += 3;
            ascii[i] = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
        }
        LOG_VERBOSE("[ZoneNameObjectDump]   +0x%03zX: %s  %s", off, hex, ascii);
    }

    // Heuristic guess at ONE possible layout (a nested FString-shaped
    // field), tried at a few plausible offsets — not a confirmed layout,
    // logged as a candidate only.
    for (size_t candidateOff : {(size_t)0x00, (size_t)0x08, (size_t)0x10, (size_t)0x18}) {
        if (candidateOff + 16 > kLen) continue;
        uintptr_t dataPtr = 0;
        int32_t num = 0, max = 0;
        std::memcpy(&dataPtr, buf + candidateOff, 8);
        std::memcpy(&num, buf + candidateOff + 8, 4);
        std::memcpy(&max, buf + candidateOff + 12, 4);
        if (dataPtr == 0 && num == 0) {
            LOG_VERBOSE("[ZoneNameObjectDump]   candidate FString-shaped field at +0x%zX: "
                "Data=null Num=0 Max=%d -- consistent with a cached EMPTY string",
                candidateOff, max);
            continue;
        }
        if (dataPtr > 0x10000 && num > 0 && num <= 512 && max >= num &&
            mem::safeReadBytes(dataPtr, (size_t)num * 2)) {
            std::vector<wchar_t> chars((size_t)num + 1, 0);
            std::memcpy(chars.data(), reinterpret_cast<const void*>(dataPtr), (size_t)num * 2);
            chars[num] = 0;
            std::wstring text(chars.data());
            // Explicit narrowing loop (not the iterator-range constructor) —
            // avoids MSVC's C4244 wchar_t->char warning on this exact
            // pattern. Fine for the printable-ASCII case we're looking for;
            // any non-ASCII code unit just truncates, which is acceptable
            // for a best-effort diagnostic label, not round-tripped data.
            std::string narrow;
            narrow.reserve(text.size());
            for (wchar_t wc : text) narrow.push_back(static_cast<char>(wc));
            LOG_VERBOSE("[ZoneNameObjectDump]   candidate FString-shaped field at +0x%zX: "
                "Data=0x%llX Num=%d Max=%d -- readable text=\"%s\"",
                candidateOff, (unsigned long long)dataPtr, num, max, narrow.c_str());
        }
    }
}

// Admin Restore, RequestRespawn investigation: FText ground-truth
// capture. See this function's own declaration comment in mod_hooks.h for
// the full rationale. DIAGNOSTIC ONLY — never blocks, delays, or modifies a
// real call; always passes through to g_originalRequestRespawn at the end
// unconditionally, including on every early-return path below.
void __fastcall HookedRequestRespawn(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. Every native-body
    // hook in this file calls this, not just one: the first attempt drained
    // only from HookedAddSpawnRequest, which turned out never to fire on a
    // live server (confirmed — the pump's own drain log never
    // appeared while notifications were queueing up fine), so nothing queued
    // ever ran. Draining from every hook means the pump works as long as ANY
    // of them fires, instead of depending on one specific hook. Cheap when
    // idle: an empty queue is one mutex lock and an early return.
    ETUM::DrainGameThreadWork();

    if (context && fframe) {
        uintptr_t locals = 0;
        if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
            // Rate-limited the same way DumpNetConnectionWindow is (Bug 2,
            // above) — this hook fires on every real player respawn, which
            // could be frequent; this is a temporary investigative dump, not
            // something meant to run at full volume indefinitely.
            static uint64_t s_lastDumpMs = 0;
            uint64_t now = GetTickCount64();
            if (now - s_lastDumpMs >= 2000ULL) {
                s_lastDumpMs = now;

                // Dump a generous window — this project's own outgoing call
                // (mod_dino_apply.cpp's CallRequestRespawn) assumed a 0x118-byte
                // params layout; dumping 0x140 (320) bytes gives margin in case
                // that assumption is short, without being unreasonably large.
                constexpr size_t kDumpLen = 0x140;
                uint8_t buf[kDumpLen] = {};
                bool readable = mem::safeReadBytes(locals, kDumpLen);
                if (readable) {
                    std::memcpy(buf, reinterpret_cast<const void*>(locals), kDumpLen);
                }

                uintptr_t ctrl = reinterpret_cast<uintptr_t>(context);
                std::wstring steamId = mem::readFStringW(ctrl + g_cfg.offsets.ti_SteamId);

                if (!readable) {
                    LOG_VERBOSE("[RequestRespawnDump] locals=0x%llX for %ls -- UNREADABLE at "
                        "0x%zX bytes, skipping dump", (unsigned long long)locals, steamId.c_str(), kDumpLen);
                } else {
                    // Capture for reuse — vtable RVA persisted, ZoneName pointer
                    // session-local only Save the two specific regions this
                    // project's own outgoing RequestRespawn call needs real
                    // (non-zero) data for — see g_capturedZoneNameObjectPtr/
                    // g_capturedCustomizerVtableRva's own declaration comments in
                    // mod_hooks.h for why they're handled differently. Re-captured
                    // on every real observation (not just the first) so this stays
                    // fresh if a game update ever changes the vtable; only actually
                    // re-persists to disk if the vtable RVA changed.
                    uintptr_t zoneNameObjectPtr = 0, customizerVtablePtr = 0;
                    std::memcpy(&zoneNameObjectPtr, buf + 0x108, 8);
                    std::memcpy(&customizerVtablePtr, buf + 0x40, 8);
                    UpdateCapturedSpawnRvasIfChanged(zoneNameObjectPtr, customizerVtablePtr);
                    // [Diagnostic, per person's request] Dump what's actually AT
                    // zoneNameObjectPtr — see DumpZoneNameObjectContents' own
                    // comment. If it turns out to be a simple/static empty string,
                    // that's a strong signal we could hand-construct a replacement
                    // instead of depending on a live capture at all.
                    if (zoneNameObjectPtr) DumpZoneNameObjectContents(zoneNameObjectPtr);

                    // Hex dump, 16 bytes per line, offset-labeled — directly
                    // comparable against CallRequestRespawn's own assumed
                    // 0x00/0x10/0x18/0x19/0x20/0x38/0x40/0x108 layout.
                    LOG_VERBOSE("[RequestRespawnDump] ENTER for %ls, locals=0x%llX, dumping 0x%zX bytes "
                        "(captured ZoneName+CustomizerVtable for reuse):",
                        steamId.c_str(), (unsigned long long)locals, kDumpLen);
                    for (size_t off = 0; off < kDumpLen; off += 16) {
                        char hex[16 * 3 + 1] = {};
                        char* p = hex;
                        for (size_t i = 0; i < 16 && (off + i) < kDumpLen; ++i) {
                            sprintf_s(p, 4, "%02X ", buf[off + i]);
                            p += 3; // "%02X " is always exactly 3 chars — fixed
                                    // advance, not sprintf_s's return value, so a
                                    // rare error return can't regress the pointer
                        }
                        LOG_VERBOSE("[RequestRespawnDump]   +0x%03zX: %s", off, hex);
                    }
                }
            }
        } else {
            LOG_DIAG("[RequestRespawnDump] FFrame->Locals unreadable at fframe+0x28");
        }
    }

    if (g_originalRequestRespawn)
        g_originalRequestRespawn(context, fframe, result);
}

// See this
// function's own declaration comment in mod_hooks.h. DIAGNOSTIC ONLY —
// never blocks, delays, or modifies a real call; always passes through to
// g_originalAddSpawnRequest at the end unconditionally.
void __fastcall HookedAddSpawnRequest(void* context, void* fframe, void* result)
{
    // Drain the real game-thread pump first, every
    // single call — not rate-limited like the diagnostic dump below, since
    // queued work (notifications, any future ProcessEvent-needing task)
    // should run as soon as there's a safe game-thread moment to run it in,
    // not throttled to once per 2 seconds. See mod_game_thread_pump.h for
    // why this hook specifically.
    ETUM::DrainGameThreadWork();

    if (fframe) {
        uintptr_t locals = 0;
        if (mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) && locals) {
            // Rate-limited the same way HookedRequestRespawn's own dump is —
            // AddSpawnRequest fires on every spawn, which could be frequent.
            static uint64_t s_lastDumpMs = 0;
            uint64_t now = GetTickCount64();
            if (now - s_lastDumpMs >= 2000ULL) {
                s_lastDumpMs = now;

                // Only need through ZoneName (spawn::ZoneName = 0x128) plus a
                // little margin — not the entire (much larger, ~0x452-byte)
                // FTISpawnData/PlayerData block. spawn::SteamId (0x10) and
                // spawn::CustomizerData (0x50) are both well within this window
                // too, matching this project's own already-confirmed FTISpawnData
                // layout (see mod_dino_apply.cpp's spawn:: table — independently
                // confirmed via this project's own successful restore, not
                // re-derived here).
                constexpr size_t kDumpLen = 0x150;
                uint8_t buf[kDumpLen] = {};
                bool readable = mem::safeReadBytes(locals, kDumpLen);
                if (readable) {
                    std::memcpy(buf, reinterpret_cast<const void*>(locals), kDumpLen);
                }

                if (!readable) {
                    LOG_VERBOSE("[AddSpawnRequestDump] locals=0x%llX -- UNREADABLE at 0x%zX bytes, "
                        "skipping dump", (unsigned long long)locals, kDumpLen);
                } else {
                    // steamId lives IN the params (spawn::SteamId, an FString),
                    // unlike RequestRespawn's own hook which can read it off
                    // `context` directly (a PlayerController there; here `context`
                    // is the GameMode instance instead, no SteamId field on it).
                    // The FString's Data pointer, once extracted from our local
                    // copy, is itself a real, live heap pointer — safe to pass to
                    // readFStringW same as any other live FString read elsewhere
                    // in this project.
                    uintptr_t steamIdDataPtr = 0;
                    std::memcpy(&steamIdDataPtr, buf + 0x10, 8);
                    std::wstring steamId = steamIdDataPtr ? mem::readFStringW(steamIdDataPtr) : L"?";

                    // Capture for reuse — vtable RVA persisted, ZoneName pointer
                    // session-local only Same two regions, same shared capture
                    // globals RequestRespawn's own hook populates — see
                    // g_capturedZoneNameObjectPtr/g_capturedCustomizerVtableRva's
                    // own declaration comments in mod_hooks.h. Re-captured on
                    // every real observation, from whichever hook fires — this
                    // one fires more often (every spawn, not just
                    // deaths/respawns), including a player's very first login.
                    uintptr_t zoneNameObjectPtr = 0, customizerVtablePtr = 0;
                    std::memcpy(&zoneNameObjectPtr, buf + 0x128, 8);
                    std::memcpy(&customizerVtablePtr, buf + 0x50, 8);
                    UpdateCapturedSpawnRvasIfChanged(zoneNameObjectPtr, customizerVtablePtr);
                    // [Diagnostic, per person's request] Same dump as
                    // HookedRequestRespawn's own — deduped internally (only
                    // logs once per distinct pointer value), so having both
                    // hooks call it is harmless, not doubled spam.
                    if (zoneNameObjectPtr) DumpZoneNameObjectContents(zoneNameObjectPtr);

                    LOG_VERBOSE("[AddSpawnRequestDump] ENTER for %ls, locals=0x%llX, dumping 0x%zX bytes "
                        "(captured ZoneName+CustomizerVtable for reuse):",
                        steamId.c_str(), (unsigned long long)locals, kDumpLen);
                    for (size_t off = 0; off < kDumpLen; off += 16) {
                        char hex[16 * 3 + 1] = {};
                        char* p = hex;
                        for (size_t i = 0; i < 16 && (off + i) < kDumpLen; ++i) {
                            sprintf_s(p, 4, "%02X ", buf[off + i]);
                            p += 3;
                        }
                        LOG_VERBOSE("[AddSpawnRequestDump]   +0x%03zX: %s", off, hex);
                    }
                }
            }
        } else {
            LOG_DIAG("[AddSpawnRequestDump] FFrame->Locals unreadable at fframe+0x28");
        }
    }

    if (g_originalAddSpawnRequest)
        g_originalAddSpawnRequest(context, fframe, result);
}

// HookedGetCharacterData REMOVED — see the InstallGetCharacterDataHook
// removal note above.

// See this function's declaration comment in mod_hooks.h for
// the full ApplyDamage signature and for why only its first three
// parameters are read.
//
// This is the only hook in this file on a combat code path — it fires once
// per direct hit, for every character on the server, not once per connect
// or once per chat message. It is written accordingly:
//
//   - Cheapest checks first. A disabled feature costs one bool read; a
//     missing FFrame costs one more.
//   - The victim's steamId decides everything, and it decides EARLY. Most
//     hits on a live server are on critters and AI, and those are dropped
//     after a single FString read, before the attacker is touched at all.
//     That early-out is what keeps the hit cache sized to the online player
//     count instead of to the wildlife population.
//   - No allocation on the drop path, no logging on the hot path (the DIAG
//     line is rate-limited), and the original is called unconditionally at
//     the end no matter what happened above.
void __fastcall HookedApplyDamage(void* context, void* fframe, void* result)
{
    // Drain the game-thread pump. Every native-body
    // hook in this file calls this, not just one: the first attempt drained
    // only from HookedAddSpawnRequest, which turned out never to fire on a
    // live server (confirmed — the pump's own drain log never
    // appeared while notifications were queueing up fine), so nothing queued
    // ever ran. Draining from every hook means the pump works as long as ANY
    // of them fires, instead of depending on one specific hook. Cheap when
    // idle: an empty queue is one mutex lock and an early return.
    ETUM::DrainGameThreadWork();

    // Not a guard against a disabled feature reaching here in normal
    // operation — mod_main.cpp doesn't install this hook at all when the
    // feature is off. It's a guard for the case where companion.ini is
    // reloaded to off while the server is running, so the hook that's
    // already inline goes inert rather than half-working.
    if (ETUM::companion::g_companionCfg.killfeedEnabled && fframe && context)
    {
        // Counted before ANY decoding. This is the one fact that separates
        // "the hook target is wrong / this function never runs on this
        // build" from "it runs fine but the parameter layout is wrong" —
        // and a real log had those two indistinguishable, because every
        // early return below touched no counter at all.
        ETUM::killfeed::NoteHookEntry();

        uintptr_t locals = 0;
        if (!mem::safeRead(reinterpret_cast<uintptr_t>(fframe) + 0x28, locals) || !locals)
        {
            ETUM::killfeed::NoteDecodeFailure();
        }
        else
        {
            uintptr_t targetPtr = 0;
            if (!mem::safeRead(locals + 0x00, targetPtr) || !targetPtr)
            {
                // Not necessarily a fault — ApplyDamage can legitimately be
                // called with a null Target. It only matters if it is the
                // ONLY thing that ever happens.
                ETUM::killfeed::NoteDecodeFailure();
            }
            else
            {
                // The victim's own steam id, read straight off the target
                // character. This is both the filter (no valid id => not a
                // player => nothing to attribute a death for) and the
                // pointer-reuse guard the death edge checks against later.
                const std::wstring victimSteamId =
                    mem::readFStringW(targetPtr + ETUM::g_cfg.offsets.char_SteamId);

                if (mem::isValidSteamId(victimSteamId))
                {
                    ETUM::killfeed::Combatant attacker;
                    if (ETUM::killfeed::ResolveCombatant(reinterpret_cast<uintptr_t>(context), attacker))
                    {
                        ETUM::killfeed::RecordHit(targetPtr, victimSteamId, attacker);

                        // bDamage is logged, never used as a filter — see
                        // the declaration comment in mod_hooks.h for why
                        // guessing wrong about it in the filtering
                        // direction is the worse of the two errors.
                        // Rate-limited hard: this is per-bite.
                        static uint64_t s_lastDiagMs = 0;
                        const uint64_t now = GetTickCount64();
                        if (now - s_lastDiagMs >= 10000ULL) {
                            s_lastDiagMs = now;
                            uint8_t bDamage = 0;
                            mem::safeRead(locals + 0x0C, bDamage);
                            LOG_DIAG("[KillFeed] Hit recorded: attacker=%ls (%ls, player=%d) -> "
                                "victim=%ls, bDamage=%u. This line is rate-limited to one per "
                                "10s; if it never appears, the ApplyDamage hook is not firing.",
                                attacker.name.c_str(), attacker.species.c_str(),
                                (int)attacker.isPlayer, victimSteamId.c_str(), (unsigned)bDamage);
                        }
                    }
                }
                else
                {
                    // The overwhelmingly common case: a hit on AI/wildlife.
                    // Counted rather than ignored so a live log can tell
                    // "the hook never fires" apart from "the hook fires,
                    // nobody has hit a player yet" — see NoteDroppedHit.
                    ETUM::killfeed::NoteDroppedHit();
                }
            }
        }
    }

    if (g_originalApplyDamage)
        g_originalApplyDamage(context, fframe, result);
}

// ── Install helpers ────────────────────────────────────────────────────────────

// Generic single-target native-body MinHook installer, shared by all four
// hook targets below. Logs MH_STATUS via MH_StatusToString for every call so
// partial-install failures are immediately legible.
static bool InstallNativeBodyHook(uintptr_t targetAddr,
                                   void* detour,
                                   NativeBodyFn* originalOut,
                                   const char* debugName)
{
    if (!targetAddr) {
        LOG_WARN("InstallNativeBodyHook: %s target address is 0 — skipping", debugName);
        return false;
    }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        LOG_ERR("InstallNativeBodyHook: %s MH_Initialize failed: %s",
                debugName, MH_StatusToString(st));
        return false;
    }

    st = MH_CreateHook(
        reinterpret_cast<LPVOID>(targetAddr),
        detour,
        reinterpret_cast<LPVOID*>(originalOut)
    );
    if (st != MH_OK) {
        LOG_ERR("InstallNativeBodyHook: %s MH_CreateHook @ 0x%llX failed: %s",
                debugName, (unsigned long long)targetAddr, MH_StatusToString(st));
        return false;
    }

    st = MH_EnableHook(reinterpret_cast<LPVOID>(targetAddr));
    if (st != MH_OK) {
        LOG_ERR("InstallNativeBodyHook: %s MH_EnableHook failed: %s",
                debugName, MH_StatusToString(st));
        MH_RemoveHook(reinterpret_cast<LPVOID>(targetAddr));
        *originalOut = nullptr;
        return false;
    }

    LOG_DIAG("InstallNativeBodyHook: %s hook installed at 0x%llX",
              debugName, (unsigned long long)targetAddr);
    return true;
}

// ── InstallSetAdminCredHook ───────────────────────────────────────────────────
bool InstallSetAdminCredHook(uintptr_t sacAddr)
{
    bool ok = InstallNativeBodyHook(
        sacAddr,
        reinterpret_cast<void*>(&HookedSetAdminCred),
        &g_originalSetAdminCred,
        "SetAdminCred");
    if (ok) s_addrSetAdminCred = sacAddr;
    return ok;
}

bool InstallBothChatHooks(uintptr_t updateChatBodyAddr, uintptr_t getChatMessageBodyAddr)
{
    bool okUpdate = InstallNativeBodyHook(
        updateChatBodyAddr,
        reinterpret_cast<void*>(&HookedUpdateChat),
        &g_originalUpdateChat,
        "UpdateChat");
    if (okUpdate) {
        s_addrUpdateChatHook = updateChatBodyAddr;
        LOG_DIAG("[ChatHook] UpdateChat hook ACTIVE @ 0x%llX",
            (unsigned long long)updateChatBodyAddr);
    }
    else {
        LOG_WARN("[ChatHook] UpdateChat hook FAILED to install @ 0x%llX",
            (unsigned long long)updateChatBodyAddr);
    }

    bool okGetMsg = InstallNativeBodyHook(
        getChatMessageBodyAddr,
        reinterpret_cast<void*>(&HookedGetChatMessage),
        &g_originalGetChatMessage,
        "GetChatMessage");
    if (okGetMsg) {
        s_addrGetChatMessageHook = getChatMessageBodyAddr;
        LOG_DIAG("[ChatHook] GetChatMessage hook ACTIVE @ 0x%llX",
            (unsigned long long)getChatMessageBodyAddr);
    }
    else {
        LOG_WARN("[ChatHook] GetChatMessage hook FAILED to install @ 0x%llX",
            (unsigned long long)getChatMessageBodyAddr);
    }

    LOG_DIAG("[ChatHook] Dual install: UpdateChat=%s GetChatMessage=%s "
        "(persistence primary='%s')",
        okUpdate ? "OK" : "FAILED",
        okGetMsg ? "OK" : "FAILED",
        g_cfg.chatHook.c_str());

    return okUpdate || okGetMsg;
}

// ── InstallK2OnLogoutHook ─────────────────────────────────────────────────────
bool InstallK2OnLogoutHook(uintptr_t logoutAddr)
{
    if (!logoutAddr) {
        LOG_DIAG("InstallK2OnLogoutHook: native body not resolved — skipping "
                 "(optional, exploratory hook; log watcher remains primary)");
        return true; // not installing an optional hook is not a failure
    }

    bool ok = InstallNativeBodyHook(
        logoutAddr,
        reinterpret_cast<void*>(&HookedK2OnLogout),
        &g_originalK2OnLogout,
        "K2_OnLogout");
    if (ok) s_addrK2OnLogout = logoutAddr;
    return ok;
}

// Install the
// diagnostic-only RequestRespawn hook. Same "0 = skip, not a failure"
// posture as K2_OnLogout above — this is investigative tooling, not a
// feature the restore path depends on.
bool InstallRequestRespawnHook(uintptr_t respawnAddr)
{
    if (!respawnAddr) {
        LOG_DIAG("InstallRequestRespawnHook: native body not resolved — skipping "
                 "(diagnostic-only hook, not required for any feature)");
        return true;
    }

    bool ok = InstallNativeBodyHook(
        respawnAddr,
        reinterpret_cast<void*>(&HookedRequestRespawn),
        &g_originalRequestRespawn,
        "RequestRespawn");
    if (ok) s_addrRequestRespawn = respawnAddr;
    return ok;
}

// Install
// the diagnostic-only AddSpawnRequest hook. Same "0 = skip, not a failure"
// posture as RequestRespawn's own install above.
bool InstallAddSpawnRequestHook(uintptr_t spawnAddr)
{
    if (!spawnAddr) {
        LOG_DIAG("InstallAddSpawnRequestHook: native body not resolved — skipping "
                 "(diagnostic-only hook, not required for any feature)");
        return true;
    }

    bool ok = InstallNativeBodyHook(
        spawnAddr,
        reinterpret_cast<void*>(&HookedAddSpawnRequest),
        &g_originalAddSpawnRequest,
        "AddSpawnRequest");
    if (ok) s_addrAddSpawnRequest = spawnAddr;
    return ok;
}

// Install the ApplyDamage hook. Same "0 = skip, not a failure"
// posture as the two diagnostic hooks above: without it the kill feed
// degrades to reporting "Unknown cause" for every death, which is a
// diminished feature rather than a broken server.
bool InstallApplyDamageHook(uintptr_t applyDamageAddr)
{
    if (!applyDamageAddr) {
        LOG_WARN("InstallApplyDamageHook: TICharacterBase::ApplyDamage native body not resolved "
                 "— kill attribution is disabled this session; every death will be recorded as "
                 "\"Unknown cause\". Everything else about the Dead Dinos panel is unaffected.");
        return true;
    }

    bool ok = InstallNativeBodyHook(
        applyDamageAddr,
        reinterpret_cast<void*>(&HookedApplyDamage),
        &g_originalApplyDamage,
        "ApplyDamage");
    if (ok) {
        s_addrApplyDamage = applyDamageAddr;
        LOG_BASIC("[KillFeed] ApplyDamage hook ACTIVE @ 0x%llX — kill attribution is live.",
            (unsigned long long)applyDamageAddr);
    }
    return ok;
}

// ── InstallGetCharacterDataHook REMOVED ──────────────────────────────────────
// Confirmed by live testing (10+ minutes, zero
// fires, including on disconnect) that hooking this native body never
// fires — the engine's internal save cycle calls the real C++
// implementation directly, bypassing reflected UFunction dispatch
// entirely (a well-known UE modding gotcha: hooking `UFunction::Func`
// only intercepts calls that go through `UFunction::Invoke`/ProcessEvent,
// not direct C++ method calls from other engine code). Pivoted to CALLING
// this function ourselves via ProcessEvent instead, same technique
// already proven in mod_camerapositionmath.cpp for
// UCurveFloat::GetFloatValue — see mod_dino_restore.cpp's
// CallAndCaptureNow(). g_scanResults.getCharacterDataFuncObj (the
// UFunction object) and g_scanResults.saveManagerCDO (the
// Default__TISaveManager instance to call it on) are what that new path
// actually needs; getCharacterDataBody (the native body address) is kept
// in ScanResults for diagnostics only now.

// ── UninstallHooks ────────────────────────────────────────────────────────────
void UninstallHooks()
{
    // MH_ALL_HOOKS disables/removes every hook this process has installed via
    // MinHook, regardless of how many independent MH_CreateHook calls were
    // made — safe to use even though we have several separate hooks.
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();

    g_originalSetAdminCred       = nullptr;
    g_originalUpdateChat         = nullptr;
    g_originalGetChatMessage     = nullptr;
    g_originalK2OnLogout         = nullptr;
    g_originalRequestRespawn     = nullptr;
    g_originalAddSpawnRequest    = nullptr;
    g_originalApplyDamage        = nullptr;

    s_addrSetAdminCred       = 0;
    s_addrUpdateChatHook = 0;
    s_addrGetChatMessageHook = 0;
    s_addrK2OnLogout         = 0;
    s_addrRequestRespawn     = 0;
    s_addrAddSpawnRequest    = 0;
    s_addrApplyDamage        = 0;

    LOG_BASIC("All hooks uninstalled");
}

} // namespace ETUM
