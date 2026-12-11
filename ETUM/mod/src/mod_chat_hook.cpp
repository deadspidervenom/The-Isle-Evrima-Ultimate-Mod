// ============================================================
// PURPOSE: Chat hook PAYLOAD implementation — UpdateChat (primary) and
//          GetChatMessage (safe fallback) handlers.
//
// Notes:
//   ARCHITECTURE: These are PAYLOAD handlers
//   only. The actual MinHook native-body installation, FFrame->Locals
//   extraction, and trampoline call-through live in mod_hooks.cpp
//   (HookedUpdateChat / HookedGetChatMessage / InstallChatHook).
//   Those trampolines call into OnUpdateChat/OnGetChatMessage below
//   with `self` = the native body's `context` (RCX) and `parms` =
//   the native body's `fframe->Locals` pointer (FFrame+0x28). Only
//   ONE of these two is ever wired up at a time, per config toggle
//   (g_cfg.chatHook) — selection happens in mod_hooks.cpp, not here.
//   Default is now "getchatmessage" (see mod_config.h/.cpp,
//   config.ini) — this is the confirmed-safe, confirmed-working hook.
//
//   UpdateChat fires once per message server-side.
//   SteamId is embedded directly in parms (Locals) at +0x28 as an
//   FString (wchar_t* Data, int32 Num). No controller dereference
//   needed — `self` here is the SENDER's controller already.
//
//   GetChatMessage fires once per RECEIVER. The sender controller
//   pointer is at parms (Locals) +0x18. We read SteamId from
//   senderCtrl+g_cfg.offsets.ti_SteamId (config-driven).
//   `self` here is the RECEIVING controller.
//   Deduplication via DJB2 hash of (steamId + DECODED message text)
//   with a config-driven window (g_cfg.chatDedupWindowMs, default
//   400ms —). Hash collisions are acceptable — worst
//   case a unique message is silently dropped (rare, non-fatal).
//
//   Previously OnGetChatMessage never decoded FText content:
//   it always passed L"" to g_playerStore.onChat(), and its dedup
//   key was `hash(steamId) ^ chatMode` with NO content component —
//   meaning a second, genuinely different message from the same
//   sender within the dedup window was silently dropped as a false
//   duplicate. Both are fixed here: OnGetChatMessage now calls
//   ReadFTextAsString() on NewText (Locals+0x00) using the exact
//   same safe technique OnUpdateChat already used for its own Text
//   field, and folds the DECODED content into the dedup key. If
//   decoding fails for a given call (Conv_TextToString not resolved,
//   or the read faults), the key falls back to the old
//   steamId-only behavior for that call only, rather than dropping
//   the message outright.
//
//   g_chatDedup cleanup runs every g_cfg.chatDedupCleanupIntervalSec
//   seconds (default 60 —) inside the handler.
//   The shared_mutex on the dedup cache is read-locked for checks and
//   write-locked only for insertions — both hooked native bodies run
//   on the engine's calling thread for that RPC, so contention here
//   is the same as it always was; the change to native-body hooking
//   does not add any new threading concerns for this cache.
//
//   Chat log format: "[UTC] [Mode   ] SteamId | DisplayName | text"
//   Written to player store via g_playerStore.onChat().
//   Chat data is NEVER passed to MySQL (enforced in player_store.cpp).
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
#include <string>
#include <algorithm>

#include "mod_chat_hook.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_presence.h"
#include "mod_player_store.h"
#include "mod_config.h"
#include "mod_layouts.h"
#include "mod_offset_scanner.h"
#include "mod_companion_server.h"  // g_companionServer.PushToAllAdmins — CHAT_LINE relay, see
#include "mod_companion_json.h"    // json::JsonEscape

namespace ETUM {

 extern InjConfig g_cfg;
// Dedup window — only needs to be wide enough to collapse
// near-simultaneous GetChatMessage fan-out to N receivers for the SAME send
// event (sub-millisecond apart in practice), not to rate-limit a sender.
// Was 3000ms, which silently dropped any second genuinely-different message
// typed within 3 seconds of the first. Now that the key also folds in the
// decoded content (see make_dedup_key/OnGetChatMessage below), the window
// width matters much less than it used to — two different messages no
// longer collide regardless of window size — but 400ms is kept as the
// sane, tight DEFAULT purely for the fan-out-collapsing purpose.
//
// Previously a compile-time constexpr with no config
// key at all. Now sourced from g_cfg.chatDedupWindowMs / config.ini's
// [chat] dedup_window_ms (default unchanged: 400). Read via a small
// accessor rather than a constexpr since it must be a runtime value now.
static inline uint64_t DedupWindowMs()
{
    return (uint64_t)(g_cfg.chatDedupWindowMs > 0 ? g_cfg.chatDedupWindowMs : 400);
}

// Cleanup sweep interval — previously hardcoded 60000ULL (60s)
// inline in DedupCache::cleanup() with no config key. Now sourced from
// g_cfg.chatDedupCleanupIntervalSec / config.ini's [chat]
// dedup_cleanup_interval_sec (default unchanged: 60).
static inline uint64_t DedupCleanupIntervalMs()
{
    int sec = g_cfg.chatDedupCleanupIntervalSec > 0 ? g_cfg.chatDedupCleanupIntervalSec : 60;
    return (uint64_t)sec * 1000ULL;
}

// ── ReadFTextAsString — call the real ProcessEvent to decode FText ──
// See mod_chat_hook.h for the full rationale/safety contract. This is a
// bare SEH-guarded function with no C++ objects requiring unwind in the
// __try block (matches the pattern already used in
// mod_offset_scanner.cpp::FNameMatchesASCII), so /EHa is not required.
namespace {
    typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

    // Params layout for a UFunction with signature FString(FText):
    //   +0x00  FText   InText     (0x10 bytes — raw copy of the caller's FText)
    //   +0x10  FString ReturnValue (wchar_t* Data, int32 Num, int32 Max)
    struct ConvTextToStringParams {
        uint8_t  InText[0x10];
        wchar_t* RetData;
        int32_t  RetNum;
        int32_t  RetMax;
    };
}

std::wstring ReadFTextAsString(uintptr_t processEventAddr,
    uintptr_t convTextToStringFuncObj,
    uintptr_t contextObj,
    const void* ftext16)
{
    if (!processEventAddr || !convTextToStringFuncObj || !contextObj || !ftext16)
        return {};

    if (!mem::safeReadBytes(reinterpret_cast<uintptr_t>(ftext16), 0x10))
        return {};

    ConvTextToStringParams params{};
    memcpy(params.InText, ftext16, 0x10);

    // Small SEH-only wrapper with no C++ objects that need destruction
    auto CallProcessEvent = [&]() -> bool {
        __try {
            auto pe = reinterpret_cast<ProcessEventFn>(processEventAddr);
            pe(reinterpret_cast<void*>(contextObj),
                reinterpret_cast<void*>(convTextToStringFuncObj),
                &params);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            LOG_WARN("[Bug 4][ReadFTextAsString] SEH fault calling Conv_TextToString via "
                "ProcessEvent (params struct layout may not match this build) — "
                "falling back to metadata-only chat logging for this message");
            return false;
        }
        };

    if (!CallProcessEvent())
        return {};

    if (!params.RetData || params.RetNum <= 1 || params.RetNum > 4096)
        return {};

    size_t byteLen = (size_t)params.RetNum * sizeof(wchar_t);
    if (!mem::safeReadBytes(reinterpret_cast<uintptr_t>(params.RetData), byteLen))
        return {};

    return std::wstring(params.RetData, (size_t)(params.RetNum - 1));
}

// ── Global deduplication cache ─────────────────────────────────────────────────
DedupCache g_chatDedup;

// ── DedupCache helpers ─────────────────────────────────────────────────────────

static uint64_t djb2_hash(const wchar_t* str, size_t len)
{
    uint64_t h = 5381ULL;
    for (size_t i = 0; i < len; ++i)
        h = ((h << 5) + h) + (uint64_t)str[i];
    return h;
}

// Combines steamId + an arbitrary "content" wide-string (previously
// always the steamId itself again as a stand-in — now callers pass the
// ACTUAL decoded message text when available; see OnGetChatMessage below).
// Caps the content portion at 64 wchars, which is plenty to distinguish
// distinct messages while keeping the hash cheap.
static uint64_t make_dedup_key(const std::wstring& steamId,
                                const wchar_t* msgData, size_t msgLen)
{
    // Combine: hash of steamId + hash of first 64 wchars of content
    uint64_t h1 = djb2_hash(steamId.c_str(), steamId.size());
    size_t   cap = (msgLen > 64u) ? 64u : msgLen;
    uint64_t h2  = djb2_hash(msgData, cap);
    // XOR-combine with a rotation to reduce collision probability
    return h1 ^ ((h2 << 32u) | (h2 >> 32u));
}

void DedupCache::cleanup()
{
    // Call with write lock already held by the caller (check_and_add).
    // Evict entries older than the dedup window.
    uint64_t now    = GetTickCount64();
    uint64_t windowMs = DedupWindowMs();
    auto it = seen.begin();
    while (it != seen.end()) {
        if (now - it->second > windowMs)
            it = seen.erase(it);
        else
            ++it;
    }
    nextCleanMs = now + DedupCleanupIntervalMs(); // was hardcoded 60000ULL
}

bool DedupCache::check_and_add(uint64_t key)
{
    uint64_t now = GetTickCount64();
    uint64_t windowMs = DedupWindowMs();

    // Fast path: shared read lock — check if key is already present
    {
        std::shared_lock<std::shared_mutex> rl(mtx);
        auto it = seen.find(key);
        if (it != seen.end() && now - it->second <= windowMs)
            return false; // duplicate
    }

    // Write path: insert or refresh
    std::unique_lock<std::shared_mutex> wl(mtx);

    // Double-check after acquiring exclusive lock
    auto it = seen.find(key);
    if (it != seen.end() && now - it->second <= windowMs)
        return false;

    seen[key] = now;

    // Periodic cleanup
    if (now >= nextCleanMs)
        cleanup();

    return true; // new message
}

// ── Persistence-primary selector ────────────────────────────────────────────
// g_cfg.chatHook still exists (config.ini [chat] chat_hook) but now only
// decides which hook's decoded messages get written to chat_log.txt /
// sessions.ndjson. Both hooks fire and log at DIAG regardless.
static inline bool IsUpdateChatPrimary()
{
    return g_cfg.chatHook == "updatechat";
}

// ── [ChatHook Diag] Raw hex dump of the FFrame->Locals window ──────────────
// TRACE-only (cheap no-op otherwise). Lets you visually confirm the struct
// layout (UpdateChatParms / GetChatMessageParms) still matches what's
// actually in memory after a game patch, the same way mod_hooks.cpp's
// NetConnection diagnostic already does for RemoteAddr.
static void LogChatParamWindow(const char* hookName, const void* parmsBase, size_t dumpBytes)
{
    if (ETUM::log::g_debugLevel < 4) return; // TRACE or above only
    if (!parmsBase) return;

    char hexBuf[512] = {};
    mem::hexDumpWindow(reinterpret_cast<uintptr_t>(parmsBase),
        0, (int)dumpBytes, hexBuf, sizeof(hexBuf));
    LOG_TRACE("[%s][ParmDump] parms=0x%llX bytes[0..0x%zX]: %s",
        hookName, (unsigned long long)(uintptr_t)parmsBase, dumpBytes, hexBuf);
}

// ── [ChatHook Diag] Scan for a SteamId-shaped FString near the expected ────
// offset. Same technique as mod_hooks.cpp's DumpNetConnectionWindow — walk
// 8-byte steps, interpret each as an FString overlay (Data/Num/Max), and
// flag any that decode to a plausible 17-digit SteamID64. Used for
// UpdateChat, where SteamId lives directly in the parms struct.
static void ScanChatParmsForSteamId(const char* hookName, uintptr_t parmsBase,
    uint32_t scanStart, uint32_t scanEnd)
{
    if (ETUM::log::g_debugLevel < 4) return; // TRACE or above only

    int candidates = 0;
    for (uint32_t off = scanStart; off <= scanEnd; off += 0x08)
    {
        wchar_t* dataPtr = nullptr;
        int32_t  num = 0, maxN = 0;
        if (!mem::safeRead(parmsBase + off, dataPtr) || !dataPtr)      continue;
        if (!mem::safeRead(parmsBase + off + 0x08, num))               continue;
        if (!mem::safeRead(parmsBase + off + 0x0C, maxN))              continue;
        if (num < 18 || num > 32 || maxN < num)                        continue; // 17 digits + null

        std::wstring candidate = mem::readFStringW(parmsBase + off);
        if (mem::isValidSteamId(candidate))
        {
            ++candidates;
            const char* tag = (off == 0x20) ? " <-- expected offset (+0x20)"
                : "  <-- UNEXPECTED offset, investigate";
            LOG_TRACE("[%s][ParmScan] parms+0x%02X: SteamId candidate '%ls'%s",
                hookName, off, candidate.c_str(), tag);
        }
    }
    if (candidates == 0)
    {
        LOG_WARN("[%s][ParmScan] No SteamId-shaped FString found anywhere in "
            "parms+0x%02X..0x%02X — the SteamId field may have moved after "
            "a game patch (see mod_config.h offsets)",
            hookName, scanStart, scanEnd);
    }
}

// ── [ChatHook Diag] Scan for the sender-controller pointer near +0x18 ──────
// GetChatMessage doesn't carry SteamId directly — it carries a controller
// pointer at the expected offset (+0x18), whose SteamId we then read via
// g_cfg.offsets.ti_SteamId. This scans nearby pointer-shaped slots and
// checks whether THEY also resolve to a live controller with a valid
// SteamId — if exactly one candidate exists and it isn't at +0x18, that's a
// strong signal the layout drifted.
static void ScanChatParmsForSenderController(uintptr_t parmsBase,
    uint32_t scanStart, uint32_t scanEnd)
{
    if (ETUM::log::g_debugLevel < 4) return; // TRACE or above only

    int candidates = 0;
    for (uint32_t off = scanStart; off <= scanEnd; off += 0x08)
    {
        uintptr_t candidatePtr = 0;
        if (!mem::safeRead(parmsBase + off, candidatePtr) || !candidatePtr) continue;
        if (!mem::safeReadBytes(candidatePtr, 0x10)) continue; // must look like a live UObject (vtable+)

        std::wstring steam = mem::readFStringW(candidatePtr + g_cfg.offsets.ti_SteamId);
        if (mem::isValidSteamId(steam))
        {
            ++candidates;
            const char* tag = (off == 0x10) ? " <-- expected offset (+0x10)"
                : "  <-- UNEXPECTED offset, investigate";
            LOG_TRACE("[GetChatMessage][ParmScan] parms+0x%02X -> obj=0x%llX SteamId='%ls'%s",
                off, (unsigned long long)candidatePtr, steam.c_str(), tag);
        }
    }
    if (candidates == 0)
    {
        LOG_WARN("[GetChatMessage][ParmScan] No live controller with a valid SteamId "
            "found in parms+0x%02X..0x%02X — sender-controller offset may have "
            "moved after a game patch", scanStart, scanEnd);
    }
}

// ── OnUpdateChat ───────────────────────────────────────────────────────────────

// See in mod_chat_hook.h — structured CHAT_LINE push, same
// envelope convention as BuildPointsUpdatePush/BuildPlaytimeUpdatePush
// ({"push":"TYPE", ...fields}) and the same JsonEscape helper those use.
std::string BuildChatLinePush(const std::wstring& steamId,
                               const std::wstring& displayName,
                               const std::wstring& text,
                               const char* chatModeName,
                               bool isAdmin)
{
    // ChatModeName() pads to a fixed width for aligned log-file text
    // (e.g. "Global "); trim that before it goes into a structured field.
    std::string mode(chatModeName);
    while (!mode.empty() && mode.back() == ' ') mode.pop_back();

    return "{\"push\":\"CHAT_LINE\",\"steamId\":\"" + companion::json::JsonEscape(steamId) +
        "\",\"displayName\":\"" + companion::json::JsonEscape(displayName) +
        "\",\"chatMode\":\"" + companion::json::JsonEscape(mode) +
        "\",\"text\":\"" + companion::json::JsonEscape(text) +
        "\",\"isAdmin\":" + (isAdmin ? "true" : "false") + "}";
}

void OnUpdateChat(void* self, void* parms)
{
    if (!self || !parms) return;

    uintptr_t parmsBase = reinterpret_cast<uintptr_t>(parms);

    // [ChatHook Diag] Raw window + offset-drift scan — TRACE only, near-zero
    // cost at DIAG and below (guarded inside each function).
    LogChatParamWindow("UpdateChat", parms, 0x38);
    ScanChatParmsForSteamId("UpdateChat", parmsBase, 0x18, 0x30);

    // The SteamId FString sits at chatlayout::UpdateChat_SenderSteamId (Data, then Num at +0x08, Max at +0x0C).
    wchar_t* steamData = nullptr;
    int32_t  steamNum = 0;
    int32_t  steamMax = 0;
    if (!mem::safeRead(parmsBase + chatlayout::UpdateChat_SenderSteamId, steamData)) return;
    if (!mem::safeRead(parmsBase + chatlayout::UpdateChat_SenderSteamId + 0x08, steamNum))  return;
    mem::safeRead(parmsBase + chatlayout::UpdateChat_SenderSteamId + 0x0C, steamMax);

    // [ChatHook Diag] Field-level sanity check, DIAG-level (always logged
    // when debug_level >= 2, unlike the TRACE-only scans above).
    LOG_DIAG("[UpdateChat][ParmCheck] SteamId_Data=0x%llX Num=%d Max=%d "
        "(expect Num in [18,128], Max>=Num)",
        (unsigned long long)(uintptr_t)steamData, steamNum, steamMax);
    if (steamMax != 0 && steamMax < steamNum) {
        LOG_WARN("[UpdateChat][ParmCheck] Max(%d) < Num(%d) — FString shape looks wrong, "
            "offset may have drifted", steamMax, steamNum);
    }

    if (!steamData || steamNum < 18 || steamNum > 128) return; // must be ≥17 chars + null
    if (!mem::safeReadBytes(reinterpret_cast<uintptr_t>(steamData),
        (size_t)steamNum * sizeof(wchar_t))) return;

    std::wstring steamId(steamData, (size_t)(steamNum - 1));
    if (!mem::isValidSteamId(steamId)) {
        LOG_WARN("[UpdateChat][ParmCheck] Decoded '%ls' at +0x20 is NOT a valid SteamID64 — "
            "either a bad chat message or the offset has drifted; see [ParmScan] "
            "TRACE lines above for candidates elsewhere in the struct", steamId.c_str());
        return;
    }

    // Read ChatMode, bIsDev, bIsAdmin from parms+0x30/+0x31/+0x32
    uint8_t modeRaw = 0;
    bool    bIsDev = false;
    bool    bIsAdmin = false;
    mem::safeRead(parmsBase + chatlayout::UpdateChat_ChatMode, modeRaw);
    mem::safeRead(parmsBase + chatlayout::UpdateChat_bIsDev, bIsDev);
    mem::safeRead(parmsBase + chatlayout::UpdateChat_bIsAdmin, bIsAdmin);

    if (modeRaw > 3) {
        LOG_WARN("[UpdateChat][ParmCheck] ChatMode raw byte=%u is outside EChatMode's "
            "known range [0..3] (Spatial/Global/Admin/Logging) — offset may have "
            "drifted", (unsigned)modeRaw);
    }
    ChatMode mode = static_cast<ChatMode>(modeRaw);

    // Resolve display name from presence registry
    auto rec = g_presence.findBySteamId(steamId);
    std::wstring displayName = rec.has_value() ? rec->displayName : steamId;

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::wstring text = ReadFTextAsString(
        imageBase + g_cfg.offsets.rva_ProcessEvent,
        g_scanResults.convTextToStringFuncObj,
        reinterpret_cast<uintptr_t>(self),
        reinterpret_cast<const void*>(parmsBase + chatlayout::UpdateChat_Text));

    LOG_DIAG("[UpdateChat] [%s] %ls | %ls (dev=%d admin=%d) text_len=%zu text='%ls' "
        "(persisted=%d)",
        ChatModeName(mode), steamId.c_str(), displayName.c_str(),
        (int)bIsDev, (int)bIsAdmin, text.size(), text.c_str(),
        (int)IsUpdateChatPrimary());

    // Only the configured primary hook writes to player-store persistence,
    // so a real chat message doesn't get double-logged to chat_log.txt now
    // that both hooks are always active.
    if (IsUpdateChatPrimary()) {
        g_playerStore.onChat(steamId, displayName, text, ChatModeName(mode), bIsAdmin);
        ETUM::companion::g_companionServer.PushToAllAdmins(
            BuildChatLinePush(steamId, displayName, text, ChatModeName(mode), bIsAdmin));
    }
}

// ── OnGetChatMessage ───────────────────────────────────────────────────────────
// Now decodes NewText (Locals+0x00) the same way OnUpdateChat
// decodes Text_FText, and folds that decoded content into the dedup key so
// distinct messages from the same sender no longer collapse into one.
void OnGetChatMessage(void* self, void* parms)
{
    if (!self || !parms) return;

    uintptr_t parmsBase = reinterpret_cast<uintptr_t>(parms);

    // [ChatHook Diag]
    LogChatParamWindow("GetChatMessage", parms, 0x38);
    ScanChatParmsForSenderController(parmsBase, 0x10, 0x28);


    uintptr_t senderCtrl = 0;
    if (!mem::safeRead(parmsBase + chatlayout::GetChatMessage_ChatPlayerController, senderCtrl) || !senderCtrl) {
        LOG_DIAG("[GetChatMessage][ParmCheck] ChatPlayerController at +0x10 is null/unreadable");
        return;
    }

    std::wstring steamId = mem::readFStringW(senderCtrl + g_cfg.offsets.ti_SteamId);

    // [ChatHook Diag] DIAG-level field check, always on at debug_level>=2.
    LOG_DIAG("[GetChatMessage][ParmCheck] ChatPlayerController=0x%llX SteamId='%ls'",
        (unsigned long long)senderCtrl, steamId.c_str());

    if (!mem::isValidSteamId(steamId)) {
        LOG_WARN("[GetChatMessage][ParmCheck] Controller at +0x18 (0x%llX) did not yield a "
            "valid SteamID64 — either a non-player controller or offset drift; see "
            "[ParmScan] TRACE lines above for other candidates", (unsigned long long)senderCtrl);
        return;
    }

    uint8_t modeRaw = 0;
    mem::safeRead(parmsBase + chatlayout::GetChatMessage_ChatMode, modeRaw);
    if (modeRaw > 3) {
        LOG_WARN("[GetChatMessage][ParmCheck] ChatMode raw byte=%u outside [0..3] — "
            "offset may have drifted", (unsigned)modeRaw);
    }
    ChatMode mode = static_cast<ChatMode>(modeRaw);

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::wstring text = ReadFTextAsString(
        imageBase + g_cfg.offsets.rva_ProcessEvent,
        g_scanResults.convTextToStringFuncObj,
        reinterpret_cast<uintptr_t>(self),
        reinterpret_cast<const void*>(parmsBase + 0x00));

    uint64_t key = !text.empty()
        ? make_dedup_key(steamId, text.c_str(), text.size())
        : make_dedup_key(steamId, steamId.c_str(), steamId.size());
    key ^= (uint64_t)modeRaw;

    if (!g_chatDedup.check_and_add(key)) {
        LOG_TRACE("[GetChatMessage] duplicate fan-out for %ls (per-receiver dedup) — skipped",
            steamId.c_str());
        return;
    }

    auto rec = g_presence.findBySteamId(steamId);
    std::wstring displayName = rec.has_value() ? rec->displayName : steamId;

    bool bIsAdmin = false;
    mem::safeRead(senderCtrl + g_cfg.offsets.ti_bIsAdminCred, bIsAdmin);

    LOG_DIAG("[GetChatMessage] [%s] %ls | %ls (admin=%d) text_len=%zu text='%ls' "
        "(persisted=%d)",
        ChatModeName(mode), steamId.c_str(), displayName.c_str(),
        (int)bIsAdmin, text.size(), text.c_str(),
        (int)!IsUpdateChatPrimary());

    if (!IsUpdateChatPrimary()) {
        g_playerStore.onChat(steamId, displayName, text, ChatModeName(mode), bIsAdmin);
        ETUM::companion::g_companionServer.PushToAllAdmins(
            BuildChatLinePush(steamId, displayName, text, ChatModeName(mode), bIsAdmin));
    }
}

void RegisterChatLayouts()
{
    ETUM::layouts::Add("UpdateChat", "Sender", &chatlayout::UpdateChat_Sender);
    ETUM::layouts::Add("UpdateChat", "Text", &chatlayout::UpdateChat_Text);
    ETUM::layouts::Add("UpdateChat", "SenderSteamId", &chatlayout::UpdateChat_SenderSteamId);
    ETUM::layouts::Add("UpdateChat", "ChatMode", &chatlayout::UpdateChat_ChatMode);
    ETUM::layouts::Add("UpdateChat", "bIsDev", &chatlayout::UpdateChat_bIsDev);
    ETUM::layouts::Add("UpdateChat", "bIsAdmin", &chatlayout::UpdateChat_bIsAdmin);
    ETUM::layouts::Add("GetChatMessage", "NewText", &chatlayout::GetChatMessage_NewText);
    ETUM::layouts::Add("GetChatMessage", "ChatPlayerController", &chatlayout::GetChatMessage_ChatPlayerController);
    ETUM::layouts::Add("GetChatMessage", "ChatMode", &chatlayout::GetChatMessage_ChatMode);
    ETUM::layouts::Add("GetChatMessage", "NoFilterMsg", &chatlayout::GetChatMessage_NoFilterMsg);
}

} // namespace ETUM
