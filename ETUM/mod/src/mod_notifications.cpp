#include "mod_notifications.h"
#include "mod_game_thread_pump.h"
#include "mod_presence.h"
#include "mod_offset_scanner.h"
#include "mod_config.h"
#include "mod_logger.h"
#include "mod_memory.h"

#include <windows.h>
#include <cstring>

namespace ETUM {

// [Convention] g_cfg is deliberately NOT extern'd from mod_config.h —
// every .cpp file that needs it adds its own local declaration (see
// mod_main.cpp's own "Defined here; extern'd in every other .cpp that
// needs it" comment, and mod_dino_restore.cpp's identical line for the
// same reason this file needs it: g_cfg.offsets.rva_ProcessEvent below).
extern InjConfig g_cfg;

namespace {
    typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

    // Same 16-byte on-the-wire layout as mod_dino_apply.cpp's own
    // UE_FString — each file in this project keeps its own minimal local
    // copy rather than sharing one header (established convention, see
    // WriteFStringW's own comment there).
    struct UE_FString { wchar_t* Data; int32_t Num; int32_t Max; };

    // Params-buffer ABI: FString param at offset 0x00 (16 bytes), FText
    // return value at offset 0x10 (16 bytes: Object ptr, ReferenceController
    // ptr) — identical layout to mod_hooks.cpp's own
    // SeedZoneNameObjectPtrFromEngine call, which already proved this
    // exact struct shape works for Conv_StringToText. Not shared with that
    // file for the same "own local copy" reason as UE_FString above.
    struct ConvStringToTextParams {
        wchar_t* InData;
        int32_t  InNum;
        int32_t  InMax;
        uint64_t RetObjectPtr;
        uint64_t RetReferenceControllerPtr;
    };

    // ClientShowNotification(const FText& Message) -> void. One param, no
    // return value — the FText IS Conv_StringToText's own return-value
    // layout above (Object ptr + ReferenceController ptr, 16 bytes),
    // reused directly as the INPUT here rather than re-deriving FText's
    // layout a second time.
    struct ClientShowNotificationParams {
        uint64_t ObjectPtr;
        uint64_t ReferenceControllerPtr;
    };

    // Same floor as mod_hooks.cpp's own (file-local, not shared)
    // IsPlausibleHeapPointer: non-null, canonical x64 user-space range —
    // a cheap sanity check against an obviously-garbage read, not a claim
    // about WHERE in that range a real pointer should land.
    bool IsPlausibleHeapPointer(uintptr_t p)
    {
        return p >= 0x10000ULL && p <= 0x00007FFFFFFFFFFFULL;
    }

    // Heap-allocates (via new, deliberately never freed — matches
    // mod_dino_apply.cpp's WriteFStringW: the FString handed to the engine
    // needs a buffer that outlives this function's own stack frame, and
    // this project's established convention for these one-off engine
    // calls is to accept the small leak rather than track an ownership
    // handoff the engine gives no hook to know is safe to act on).
    void WriteFStringW(UE_FString& out, const std::wstring& value)
    {
        if (value.empty()) {
            out.Data = nullptr;
            out.Num = 0;
            out.Max = 0;
            return;
        }
        int32_t count = (int32_t)value.size() + 1; // +1 for null terminator, matches Num's documented meaning
        wchar_t* buf = new wchar_t[count];
        std::memcpy(buf, value.c_str(), (size_t)count * sizeof(wchar_t));
        out.Data = buf;
        out.Num = count;
        out.Max = count;
    }

    // SEH-only, no C++ objects needing unwind in the guarded block — same
    // convention as mod_game_thread_pump.cpp's CallQueuedFn_SEH and
    // mod_hooks.cpp's CallConvStringToText_SEH.
    __declspec(noinline) bool CallProcessEvent_SEH(ProcessEventFn pe, void* obj, void* func, void* params)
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

void ShowNotification(const std::wstring& steamId64, const std::wstring& message)
{
    if (message.empty()) return;

    // [Diagnostic] Logged at ENQUEUE time, before the pump is involved at
    // all. Pair this with the "[GameThreadPump] Drained" line — if you see
    // this but never a drain, the pump's drain point
    // (HookedAddSpawnRequest) isn't firing and no queued engine call will
    // ever run; if you see both but no "[Notifications] Sent", the failure
    // is inside the lambda below and one of its own WARN lines says which.
    LOG_DIAG("[Notifications] Queued for %ls: '%ls'", steamId64.c_str(), message.c_str());

    // Copy both by value into the lambda — they must survive until the
    // pump actually drains, which could be a few seconds from now (see
    // mod_game_thread_pump.h for why), well past this function's own
    // return.
    EnqueueGameThreadWork([steamId64, message]() {
        if (!g_scanResults.convStringToTextFuncObj || !g_scanResults.clientShowNotificationFuncObj) {
            LOG_WARN("[Notifications] Conv_StringToText and/or ClientShowNotification UFunction "
                "not resolved this session — dropping notification for %ls: '%ls'",
                steamId64.c_str(), message.c_str());
            return;
        }
        if (!g_cfg.offsets.rva_ProcessEvent) {
            LOG_WARN("[Notifications] ProcessEvent RVA not configured — dropping notification "
                "for %ls.", steamId64.c_str());
            return;
        }

        // Resolved HERE, at drain time, not when ShowNotification was
        // originally called — a controllerAddr captured up front could go
        // stale (disconnect, respawn, pawn/controller churn) across
        // however long the message sat queued. PresenceRegistry's own
        // controllerAddr field is already documented "re-validate before
        // every access" for exactly this reason.
        auto rec = g_presence.findBySteamId(steamId64);
        if (!rec.has_value() || !rec->controllerAddr) {
            LOG_DIAG("[Notifications] %ls has no live controller — dropping notification "
                "(not currently connected, or not linked to a controller yet): '%ls'",
                steamId64.c_str(), message.c_str());
            return;
        }
        uintptr_t controllerAddr = rec->controllerAddr;
        if (!IsPlausibleHeapPointer(controllerAddr) || !mem::safeReadBytes(controllerAddr, 0x8)) {
            LOG_WARN("[Notifications] %ls's controllerAddr=0x%llX is not currently a readable "
                "live pointer — dropping notification.",
                steamId64.c_str(), (unsigned long long)controllerAddr);
            return;
        }

        uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto pe = reinterpret_cast<ProcessEventFn>(imageBase + g_cfg.offsets.rva_ProcessEvent);

        // Step 1: build a real, engine-constructed FText for `message` via
        // Conv_StringToText, called on the player's own controller as
        // context. Conv_TextToString (mod_chat_hook.cpp's ReadFTextAsString)
        // already established that an arbitrary, unrelated live UObject*
        // works fine as ProcessEvent's context for these pure library
        // functions, which don't touch `this` — the controller is already
        // guaranteed live right here, so there's no reason to reach for a
        // separate CDO the way the ZoneName startup seed does.
        ConvStringToTextParams textParams{};
        WriteFStringW(*reinterpret_cast<UE_FString*>(&textParams), message);

        if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(controllerAddr),
            reinterpret_cast<void*>(g_scanResults.convStringToTextFuncObj), &textParams))
        {
            LOG_WARN("[Notifications] SEH fault calling Conv_StringToText for %ls — dropping "
                "notification.", steamId64.c_str());
            return;
        }
        if (!IsPlausibleHeapPointer((uintptr_t)textParams.RetObjectPtr)) {
            LOG_WARN("[Notifications] Conv_StringToText returned an implausible Object pointer "
                "(0x%llX) for %ls — dropping notification.",
                (unsigned long long)textParams.RetObjectPtr, steamId64.c_str());
            return;
        }

        // Step 2: call ClientShowNotification(FText) on the SAME
        // controller — this IS the RPC dispatch itself; the engine's own
        // replication system takes it from here and sends it to the
        // actual owning client connection.
        ClientShowNotificationParams notifyParams{};
        notifyParams.ObjectPtr = textParams.RetObjectPtr;
        notifyParams.ReferenceControllerPtr = textParams.RetReferenceControllerPtr;

        if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(controllerAddr),
            reinterpret_cast<void*>(g_scanResults.clientShowNotificationFuncObj), &notifyParams))
        {
            LOG_WARN("[Notifications] SEH fault calling ClientShowNotification for %ls — "
                "notification not delivered.", steamId64.c_str());
            return;
        }

        LOG_DIAG("[Notifications] Sent to %ls: '%ls'", steamId64.c_str(), message.c_str());
    });
}

} // namespace ETUM
