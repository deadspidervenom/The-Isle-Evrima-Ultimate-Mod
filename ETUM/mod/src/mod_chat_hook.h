#pragma once
// ============================================================
// PURPOSE: Chat hook handler declarations for the UpdateChat (primary) and
//          GetChatMessage (safe fallback) native-body hooks.
//
// Notes:
//   ARCHITECTURE: Both UpdateChat and
//   GetChatMessage are now hooked the SAME way SetAdminCred is —
//   direct MinHook inline hook on the function's native C++ body
//   (UFunction+0xD8), found via mod_offset_scanner's GUObjectArray
//   walk. There is no shared ProcessEvent-style dispatch; the actual
//   MH_CreateHook calls live in mod_hooks.cpp
//   (InstallChatHook/HookedUpdateChat/HookedGetChatMessage). This
//   file's OnUpdateChat/OnGetChatMessage are the PAYLOAD handlers —
//   mod_hooks.cpp's native-body trampolines call into these after
//   extracting parameters from FFrame->Locals.
//
//           Only ONE of UpdateChat/GetChatMessage is installed at a time
//           (config toggle, unchanged from before) — but the selected one
//           is now hooked directly at its own RVA, not dispatched.
//
//   `chat_hook` now DEFAULTS to "getchatmessage" (see
//   mod_config.h/InjConfig::chatHook and config.ini). UpdateChat
//   remains available as an opt-in/experimental toggle for anyone
//   who wants to test it, but is no longer the shipped default —
//   GetChatMessage is the confirmed-safe, confirmed-working path.
//
//   UpdateChat FFrame->Locals layout:
//   +0x00  FText Sender         (0x10 bytes, opaque — skip)
//   +0x10  FText Text           (0x10 bytes, opaque — skip)
//   +0x20  wchar_t* SteamId_Data   ← read this
//   +0x28  int32  SteamId_Num
//   +0x2C  int32  SteamId_Max
//   +0x30  uint8  ChatMode       (0=Spatial 1=Global 2=Admin 3=Logging)
//   +0x31  bool   bIsDev
//   +0x32  bool   bIsAdmin
//   context (RCX) = ATIPlayerController* of the SENDER for UpdateChat.
//
//   GetChatMessage FFrame->Locals layout:
//   +0x00  FText NewText        (0x10 bytes, opaque)
//   +0x10  UObject* pad         (0x08 bytes)
//   +0x18  UObject* ChatPlayerController ← SENDER; read SteamId at
//                  g_cfg.offsets.ti_SteamId (config-driven)
//   +0x20  uint8   ChatMode
//   +0x28  FText NoFilterMsg    (0x10 bytes, opaque)
//   context (RCX) = ATIPlayerController* of the RECEIVER for GetChatMessage
//   (fires once per receiver — this is why dedup is needed).
//
//   GetChatMessage fires ONCE PER RECEIVER. Deduplicate on
//   (senderSteam, ACTUAL message content hash, chatMode) within a
//   short window. UpdateChat fires ONCE per message — no
//   deduplication needed.
//
//   FTEXT CONTENT EXTRACTION now applies to BOTH hooks.
//   FText is opaque (TSharedRef wrapper, no safe raw-memory decode).
//   Instead of guessing at ITextData's vtable layout, we CALL the
//   engine's own /Script/Engine.KismetTextLibrary:Conv_TextToString
//   UFunction via the real (unhooked) ProcessEvent — see
//   ReadFTextAsString() in mod_chat_hook.cpp. This is safe ONLY
//   because OnUpdateChat/OnGetChatMessage run synchronously inside
//   a native-body hook that itself executes on the game thread
//   during RPC dispatch ('s threading note —
//   calling INTO ProcessEvent ourselves is fine; it's only
//   intercepting calls made BY the engine into it that's dead on
//   this engine fork). Never call ReadFTextAsString() from the
//   heartbeat thread or any other background thread.
//
//           Previously, OnGetChatMessage did NOT decode content at all —
//           it always logged/stored an empty message string, and its dedup
//           key was `hash(steamId) ^ chatMode` with NO content component,
//           meaning any second, genuinely-different message from the same
//           sender within the dedup window was silently discarded as a
//           false "duplicate". Both are now fixed:
//             - OnGetChatMessage calls ReadFTextAsString() on NewText
//               (Locals+0x00) using the RECEIVING controller (`self`) as
//               ProcessEvent's context object (any live UObject* works —
//               Conv_TextToString is a static BlueprintFunctionLibrary
//               function and never dereferences its context).
//             - The dedup key now hashes the DECODED content (falling back
//               to the old steamId-only behavior only if decoding fails
//               for that particular call — e.g. Conv_TextToString wasn't
//               resolved at startup, or the FText read faults), so two
//               genuinely different messages from the same sender no
//               longer collide.
//           Window is g_cfg.chatDedupWindowMs (default 400ms —,
//           previously a compile-time kDedupWindowMs constant) — that
//           only needs to be wide enough to collapse near-simultaneous
//           fan-out to N receivers for the same send event, not to
//           rate-limit typing.
//
//   Chat log format: "[UTC] [Mode   ] SteamId | DisplayName | text"
//   Written to TheIsleETUM\data\players\<steamid>\chat_log.txt (local only).
//   NEVER written to MySQL regardless of config.
//
//   Live relay (Companion App "Chat Logs" panel): each real,
//   decoded, deduped chat message — the SAME message that reaches
//   g_playerStore.onChat() below, gated by the same
//   IsUpdateChatPrimary()/!IsUpdateChatPrimary() split so a
//   message is pushed exactly once regardless of which hook is
//   active — is also broadcast live via
//   ETUM::companion::g_companionServer.PushToAllAdmins() as a
//   structured CHAT_LINE push:
//             {"push":"CHAT_LINE","steamId":"...","displayName":"...",
//              "chatMode":"...","text":"...","isAdmin":true|false}
//   Structured fields (not a pre-formatted string) deliberately,
//   unlike LOG_LINE — the decoded chat data is already broken out
//   into fields here, and structured fields let the client
//   format/filter/color by chatMode or isAdmin however it wants,
//   matching the convention BuildPointsUpdatePush already
//   established (structured fields over a flat pre-rendered
//   string). See BuildChatLinePush() in mod_chat_hook.cpp.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <string>
#include <atomic>
#include <shared_mutex>
#include <unordered_map>

namespace ETUM {

// ── Chat mode enum ─────────────────────────────────────────────────────────────
// Must match EChatMode in the game — confirmed from Blueprint export.
enum class ChatMode : uint8_t {
    Spatial  = 0,
    Global   = 1,
    Admin    = 2,
    Logging  = 3,
};

inline const char* ChatModeName(ChatMode m) {
    switch (m) {
    case ChatMode::Spatial:  return "Spatial";
    case ChatMode::Global:   return "Global ";
    case ChatMode::Admin:    return "Admin  ";
    case ChatMode::Logging:  return "Logging";
    default:                 return "???    ";
    }
}

// ── Parameter layouts of the two game chat functions ─────────────────────────
// Where each parameter sits inside the function's parameter block (FFrame->Locals).
// Plain variables: offsets.ini ([UpdateChat] and [GetChatMessage]) overrides them at
// startup. Both functions belong to TIPlayerController.
namespace chatlayout {
    inline uintptr_t UpdateChat_Sender        = 0x00;   // FText
    inline uintptr_t UpdateChat_Text          = 0x10;   // FText
    inline uintptr_t UpdateChat_SenderSteamId = 0x20;   // FString (data pointer, then Num at +0x08, Max at +0x0C)
    inline uintptr_t UpdateChat_ChatMode      = 0x30;   // uint8 EChatMode
    inline uintptr_t UpdateChat_bIsDev        = 0x31;   // bool
    inline uintptr_t UpdateChat_bIsAdmin      = 0x32;   // bool

    inline uintptr_t GetChatMessage_NewText              = 0x00;   // FText
    inline uintptr_t GetChatMessage_ChatPlayerController = 0x10;   // ATIPlayerController* (the sender)
    inline uintptr_t GetChatMessage_ChatMode             = 0x18;   // uint8 EChatMode
    inline uintptr_t GetChatMessage_NoFilterMsg          = 0x20;   // FText (unused today)
}

// Registers the chatlayout:: values with the layout loader (see mod_layouts.h).
void RegisterChatLayouts();

// ── Deduplication cache (for GetChatMessage fallback only) ────────────────────
// Key: djb2(steamId64) ^ djb2(decoded message content) ^ chatMode.
// Falls back to djb2(steamId64) alone (old behavior) only if FText decoding
// fails for that call — see check_and_add() call sites in mod_chat_hook.cpp.
// Value: timestamp when last seen (GetTickCount64)
// Window: g_cfg.chatDedupWindowMs (default 400ms —). Cleared of
// stale entries every g_cfg.chatDedupCleanupIntervalSec seconds (default 60).
struct DedupCache {
    mutable std::shared_mutex   mtx;
    std::unordered_map<uint64_t, uint64_t> seen; // hash → lastSeenMs
    uint64_t nextCleanMs = 0;

    void cleanup();
    bool check_and_add(uint64_t key);  // returns true if NEW (not a duplicate)
};

// Decode an FText's content to a std::wstring by calling the real
// engine ProcessEvent (NOT the hooked one — mod_hooks.cpp only hooks
// individual native bodies, never ProcessEvent itself) to invoke
// UKismetTextLibrary::Conv_TextToString. MUST be called from the game
// thread — safe from inside OnUpdateChat/OnGetChatMessage, unsafe anywhere
// else in this codebase.
//
// ftext16 must point to exactly 16 readable bytes containing the raw FText
// value (e.g. a pointer into FFrame->Locals at the FText's offset).
// contextObj is any valid, currently-live UObject* — Conv_TextToString is a
// static BlueprintFunctionLibrary function and its native implementation
// does not dereference the context, but ProcessEvent still requires a
// non-null one; the controller already in hand at the call site is fine
// (this is true for BOTH hooks: UpdateChat's sender controller and
// GetChatMessage's receiving controller are equally valid here).
//
// Returns an empty wstring (never throws/crashes) if the function wasn't
// resolved at startup, the call faults, or the returned FString is
// unreadable/implausible.
std::wstring ReadFTextAsString(uintptr_t processEventAddr,
                                uintptr_t convTextToStringFuncObj,
                                uintptr_t contextObj,
                                const void* ftext16);

// ── Chat hook PAYLOAD handlers (implementations in mod_chat_hook.cpp) ─────────
// Called from mod_hooks.cpp's HookedUpdateChat/HookedGetChatMessage native-body
// trampolines, AFTER they've resolved `context` and `fframe->Locals`. The
// `self`/`parms` signature here matches the old call convention so the handler
// bodies themselves are unchanged — only the caller (mod_hooks.cpp) changed.

// Fires once per chat message. self = ATIPlayerController* (sender).
// parms = FFrame->Locals, overlaid as UpdateChatParms* (see layout above).
// [CAUTION] Intercepting only — never call this function from mod code (crash risk).
void OnUpdateChat(void* self, void* parms);

// Fires once per chat-message RECEIVER. self = ATIPlayerController* (a receiver).
// Must deduplicate using g_chatDedup — now on ACTUAL decoded
// message content, not steamId-only.
// parms = FFrame->Locals: FText at +0x00, ATIPlayerController* sender at +0x18,
// EChatMode at +0x20.
void OnGetChatMessage(void* self, void* parms);

// Builds the CHAT_LINE push payload for a single decoded chat message —
// see above. Called from OnUpdateChat/OnGetChatMessage right next
// to their existing g_playerStore.onChat() call (same site, same guard),
// never on its own.
std::string BuildChatLinePush(const std::wstring& steamId,
                               const std::wstring& displayName,
                               const std::wstring& text,
                               const char* chatModeName,
                               bool isAdmin);

// ── Global deduplication cache (GetChatMessage path) ─────────────────────────
extern DedupCache g_chatDedup;

} // namespace ETUM
