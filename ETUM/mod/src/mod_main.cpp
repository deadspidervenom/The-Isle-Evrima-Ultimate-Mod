// ============================================================
// PURPOSE: modMain — full startup sequence for the IsleETUM server-side DLL.
//          Called from DllMain on a dedicated thread (DLL_PROCESS_ATTACH).
//          Never called from the game thread.
//
// Notes:
//   ARCHITECTURE:
//   ProcessEvent hooking NEVER fires on this engine fork. Every hooked
//   UFunction (SetAdminCred, UpdateChat, GetChatMessage) is hooked
//   directly at its own native C++ body address via MinHook — there
//   is no shared dispatch point. All addresses are resolved in ONE
//   GUObjectArray walk: OffsetScanner::FindNativeBodies() →
//   g_scanResults. Camera-manager hooking (ServerUpdateCamera) has
//   been REMOVED — ETUM listener orientation is read directly from
//   AController::ControlRotation in the position poll thread
//   (mod_heartbeat.cpp), so no camera-manager UFunction is scanned
//   for, hooked, or called any more.
//
//   Startup order:
//             1. Locate DLL directory → derive all config paths
//             2. Init logger at level 1 (basic) until config is loaded
//             3. Load config.ini + offsets.ini via loadConfig()
//             4. Re-init logger at configured level
//             5. Init Winsock (required before any socket calls)
//             6. Init proxy (forward version.dll exports)
//             7. Start PlayerStore write thread
//             8. Start LogWatcher (TheIsle.log tail — secondary disconnect path)
//             9. WaitForServerReady() — block until LoadMap completes, so
//                GUObjectArray is fully populated before we walk it.
//            10. Resolve image base, verify PE timestamp
//                to become a valid readable pointer (general readiness gate —
//                NOT used to find ProcessEvent any more; that path is dead).
//            11. OffsetScanner::FindNativeBodies() — ONE GUObjectArray walk
//                that resolves native body addresses for SetAdminCred,
//                UpdateChat, and GetChatMessage into g_scanResults.
//            12. InstallSetAdminCredHook(g_scanResults.setAdminCredBody) —
//                PRIMARY hook, MinHook on the native body directly.
//            13. InstallChatHook(bodyAddr, isUpdateChatMode) — exactly ONE of
//                UpdateChat/GetChatMessage, selected by g_cfg.chatHook,
//                bodyAddr taken from g_scanResults for whichever was chosen.
//            14. (removed — no camera-manager hook installed any more)
//            15. Start TCP server
//            16. Start heartbeat + position poll thread (HeartbeatThread also
//                owns DrainUFunctionCallQueue() now — see mod_heartbeat.cpp)
//            17. Wait for g_running == false (shutdown signal)
//            18. Ordered teardown
//
//   g_running is an atomic<bool>. Shutdown happens when the game process
//   exits (DLL_PROCESS_DETACH). On process termination lpReserved != NULL
//   so DllMain skips cleanup; we skip too.
//
//   All offsets from offsets.ini (modOffsets) are copied into g_cfg.
//   The SetAdminCred hook (the PRIMARY hook) is found at startup by
//   walking GUObjectArray, not from an RVA. g_cfg.offsets.rva_ProcessEvent
//   is used for manually calling Conv_TextToString from the chat hook —
//   version.dll must NEVER hook that address (confirmed dead on this
//   engine fork).
//
//   If native body resolution fails (game patched, GUObjectArray not
//   yet populated, etc.), the mod still runs but the affected
//   hook(s) simply never fire — LOG_WARN/LOG_ERR is emitted per target.
//   SetAdminCred failing is fatal to linking (players will not link)
//   but is NOT fatal to the process — we keep running so TCP/logging/
//   diagnostics stay alive. After a game update the offsets are
//   refreshed by the automatic update (mod_offset_updater.h) or by
//   UpdateOffsets.bat; the server must be restarted to use them.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <WinSock2.h>
#include <cstdint>
#include <atomic>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <sstream>
#include <algorithm>

// mod modules
//
// NOTE: mod_config.cpp and mod_proxy.cpp are each their own translation unit in
// the .vcxproj (<ClCompile Include="src\mod_config.cpp"/> etc.). Do NOT #include
// them here as well — that compiles their definitions twice (once in their own
// .obj, once inside mod_main.obj) and the linker fails with LNK2005 "already
// defined". Only their declarations (the .h files) belong here.
//
// ISLE_LOGGER_IMPL must be defined in EXACTLY ONE .cpp in the whole project.
// This is that one file. Do not add ISLE_LOGGER_IMPL to the project's global
// PreprocessorDefinitions — if every .cpp defines it, every .obj gets its own
// copy of g_logMtx/write()/etc. and the linker fails with LNK2005 for all of them.
#define ISLE_LOGGER_IMPL
#include "mod_logger.h"
#include "mod_build_id.h"
#include "mod_memory.h"
#include "mod_config.h"
#include "mod_offset_scanner.h"
#include "mod_offset_updater.h"          // automatic offsets.ini update
#include "mod_layouts.h"                  // struct layouts from offsets.ini
#include "mod_dino_apply.h"               // ETUM::dino_apply::RegisterLayouts
#include "mod_map_zones.h"                // ETUM::companion::RegisterMapZoneLayouts
#include "mod_hooks.h"
#include "mod_custom_prime.h"
#include "mod_chat_hook.h"
#include "mod_presence.h"
#include "mod_snapshot.h"
#include "mod_heatmap.h"
#include "mod_dino_restore.h"   // ETUM::dino_restore::ClearCaptureTrack
#include "mod_player_store.h"
#include "mod_heartbeat.h"
#include "mod_logwatcher.h"
#include "mod_offset_report.h"  // offset_health.txt — the patch-day inventory
#include "mod_ice_client.h"         // g_iceClient.start() — was never called
#include "mod_ice_host_publish.h"   // RegisterWithIceClient() — was never called either
#include "mod_ice_channel_bootstrap.h"
#include "mod_group_channel_prefs.h"
#include "mod_ice_obfuscation.h"    // StartSelfHealTimer() — was never called either
#include "mod_killfeed.h"   // RecordLoggedKill — fed from LogWatcher's kill callback
#include "mod_tcp_server.h"
#include "mod_features.h"
#include "mod_mysql_autofill.h" // ETUM::mysql::AutoFillSchemaIfNeeded
#include "mod_companion_config.h"
#include "mod_companion_admin.h"
#include "mod_companion_bans.h"
#include "mod_party.h"
#include "mod_waypoints.h"
#include "mod_rcon_client.h"
#include "mod_companion_credentials.h"
#include "mod_companion_validation.h"
#include "mod_companion_server.h"
#include "mod_companion_points.h"      // Point System
#include "mod_companion_affiliates.h"  // Content Creator System
#include "mod_dino_skins.h"            // Point Shop — Skins (admin presets + custom skins)
#include "mod_log_relay.h"             // Server Log / Mod Log / Mixed Log

#pragma comment(lib, "ws2_32.lib")

// mod_proxy.cpp has no header of its own — forward-declare its three exports here.
// (Defined in mod_proxy.cpp, compiled as its own translation unit by the project.)
bool     ProxyInit();
void     ProxyShutdown();
HMODULE  ProxyGetRealDll();

namespace ETUM {

// ── Global config instance ────────────────────────────────────────────────────
// Defined here; extern'd in every other .cpp that needs it.
InjConfig g_cfg;

// ── Server Log / Mod Log relay tailers ─────────────────────────────────────
// Two instances of the same generic class, one per file, distinguished only
// by the "source" string baked into each pushed LOG_LINE — see
// mod_log_relay.h's own doc comment for why this is deliberately separate
// from LogWatcher rather than an extension of it. File-scope (not extern'd
// elsewhere) since nothing outside this translation unit needs to touch
// them directly — start()/stop() calls both live here.
static ETUM::companion::LogRelayTailer g_serverLogRelay;
static ETUM::companion::LogRelayTailer g_modLogRelay;

// ── Shutdown flag ─────────────────────────────────────────────────────────────
static std::atomic<bool> g_running{ false };

// ── Helper: get the directory containing this DLL ────────────────────────────
static std::wstring GetDllDirectory(HMODULE hModule)
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(hModule, path, MAX_PATH);

    // Strip the filename — keep everything up to (and including) the last backslash
    for (int i = (int)wcslen(path) - 1; i >= 0; --i)
    {
        if (path[i] == L'\\' || path[i] == L'/')
        {
            path[i] = L'\0';
            break;
        }
    }
    return std::wstring(path);
}

// ── Helper: derive TheIsle.log path from the DLL directory ───────────────────
// The DLL sits at:  TheIsle\Binaries\Win64\version.dll
// The log sits at:  TheIsle\Saved\Logs\TheIsle.log
// So from Win64\ we go up two levels (Win64 → Binaries → TheIsle) then down
// into Saved\Logs\.
static std::wstring DeriveServerLogPath(const std::wstring& dllDir)
{
    // dllDir is already the Win64 folder (no trailing backslash).
    return dllDir + L"\\..\\..\\Saved\\Logs\\TheIsle.log";
}

// ── Helper: wait for GEngine to become non-null ───────────────────────────────
// General "engine has finished enough init" readiness gate, used before we
// trust any GUObjectArray reads in OffsetScanner::FindNativeBodies(). This is
// NOT used to locate ProcessEvent any more — that hook point is confirmed
// dead on this engine fork. GEngine becoming a valid,
// readable pointer is just a convenient, cheap signal that the engine is up.
// Returns the live GEngine* address, or 0 on timeout.
// ── Helper: wait for GUObjectArray to be populated ────────────────────────────
// GEngine is not a UE4SS-scanned symbol on this build (confirmed absent from
// its pattern-scan output) and is not dereferenced anywhere in this codebase
// for anything but a readiness probe — so gate directly on the thing that
// actually matters: GUObjectArray.ObjObjects having a non-null Objects
// pointer and a sane NumElements. This is exactly what FindNativeBodies()
// needs to be true before it walks the array.
static constexpr uint32_t kObjArrOffsetsPtr = 0x10; // FUObjectItem** Objects
static constexpr uint32_t kObjArrOffsetsNum = 0x24; // int32 NumElements

static bool WaitForObjectArrayReady(uintptr_t imageBase, int maxWaitMs)
{
    uintptr_t guObjArr = imageBase + g_cfg.offsets.rva_GObjects;
    int elapsed = 0;

    while (elapsed < maxWaitMs)
    {
        uintptr_t objsPtr = 0;
        int32_t   numElems = 0;

        if (mem::safeRead(guObjArr + kObjArrOffsetsPtr, objsPtr) && objsPtr &&
            mem::safeRead(guObjArr + kObjArrOffsetsNum, numElems) && numElems > 1000)
        {
            LOG_DIAG("WaitForObjectArrayReady: GUObjectArray ready — "
                     "Objects=0x%llX NumElements=%d",
                     (unsigned long long)objsPtr, numElems);
            return true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        elapsed += 500;
    }

    LOG_WARN("WaitForObjectArrayReady: timeout after %dms — GUObjectArray never "
             "became populated (Objects/NumElements still invalid)", maxWaitMs);
    return false;
}

// ── WaitForServerReady ────────────────────────────────────────────────────────
// Blocks until the server log contains the "LoadMap complete" marker for a
// non-TitleMap. This ensures GUObjectArray is fully populated before we touch
// it.
//
// Returns true when the server is ready. Returns false on timeout (proceeds
// anyway after logging a warning) or if the log was never found (falls back to
// a 30-second fixed wait).
//
// logPath:       wide-string path to TheIsle.log (derived from DLL directory).
// validMapPaths: comma-separated substrings; empty = accept any non-TitleMap.

static bool WaitForServerReady(const std::wstring& logPath,
                                const std::string&  validMapPaths)
{
    // The log line that means the map has finished loading (config.ini [log_patterns] ready_marker).
    const char* kReadyMarker = g_cfg.readyMarker.c_str();
    // [Logging rework] Exactly one BASIC line at the start of this wait.
    LOG_BASIC("Waiting for server to be ready");

    // 5-second settle: ensures the log file belongs to this session.
    LOG_DIAG("[ready] Waiting 5 s for server log to belong to the current session.");
    std::this_thread::sleep_for(std::chrono::milliseconds(5000));

    char logPathA[MAX_PATH] = {};
    WideCharToMultiByte(CP_ACP, 0, logPath.c_str(), -1, logPathA, MAX_PATH, nullptr, nullptr);

    LOG_DIAG("[ready] Monitoring: '%s'", logPathA);
    LOG_DIAG("[ready] Marker:     '%s'", kReadyMarker);
    LOG_DIAG("[ready] Timeout:    %u s", g_cfg.readyTimeoutMs / 1000);
    if (!validMapPaths.empty())
        LOG_DIAG("[ready] Valid maps: '%s'", validMapPaths.c_str());
    else
        LOG_DIAG("[ready] Valid maps: (any non-TitleMap)");

    bool fileEverFound = false;
    DWORD totalMs      = 0;

    for (; totalMs < g_cfg.readyTimeoutMs; totalMs += g_cfg.readyPollMs)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(g_cfg.readyPollMs));

        if (totalMs > 0 && (totalMs % g_cfg.readyHeartbeatMs) == 0)
        {
            LOG_DIAG("[ready] Still waiting... (%u s / %u s) fileFound=%d",
                      totalMs / 1000, g_cfg.readyTimeoutMs / 1000, (int)fileEverFound);
        }

        HANDLE hFile = CreateFileA(
            logPathA,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (hFile == INVALID_HANDLE_VALUE)
        {
            if (!fileEverFound && totalMs >= g_cfg.readyFileMissingFallbackMs)
            {
                LOG_WARN("[ready] Log file '%s' not found after %u s. "
                         "Falling back to 30-second fixed wait.",
                         logPathA, totalMs / 1000);
                std::this_thread::sleep_for(std::chrono::milliseconds(30000));
                return false;
            }
            continue;
        }

        fileEverFound = true;

        static constexpr DWORD kTailBytes = 262144;
        LARGE_INTEGER fileSize{};
        GetFileSizeEx(hFile, &fileSize);
        DWORD readSize = (DWORD)std::min((LONGLONG)kTailBytes, fileSize.QuadPart);
        LONG  seekOff  = (LONG)std::max(0LL, fileSize.QuadPart - (LONGLONG)kTailBytes);

        SetFilePointer(hFile, seekOff, nullptr, FILE_BEGIN);
        std::vector<char> buf((size_t)readSize + 1, '\0');
        DWORD bytesRead = 0;
        ReadFile(hFile, buf.data(), readSize, &bytesRead, nullptr);
        CloseHandle(hFile);

        if (bytesRead == 0) continue;
        buf[bytesRead] = '\0';

        // Find the LAST occurrence of the marker
        const char* lastMarker = nullptr;
        const char* search     = buf.data();
        while ((search = strstr(search, kReadyMarker)) != nullptr)
        {
            lastMarker = search;
            ++search;
        }
        if (!lastMarker) continue;

        // Extract the full line containing the marker
        const char* lineStart = lastMarker;
        while (lineStart > buf.data() && *(lineStart - 1) != '\n') --lineStart;

        std::string fullLine;
        for (const char* p = lineStart; *p && *p != '\n' && *p != '\r'; ++p)
            fullLine += *p;
        LOG_DIAG("[ready] Full line: %s", fullLine.c_str());

        // Extract the map path (text after the marker)
        std::string afterMarker;
        const char* ap = lastMarker + strlen(kReadyMarker);
        while (*ap && *ap != '\n' && *ap != '\r') afterMarker += *ap++;
        size_t trimStart = afterMarker.find_first_not_of(" \t");
        if (trimStart != std::string::npos) afterMarker = afterMarker.substr(trimStart);
        LOG_DIAG("[ready] Map path: '%s'", afterMarker.c_str());

        // Skip TitleMap — it loads before the real game map
        if (fullLine.find("TitleMap") != std::string::npos)
        {
            LOG_DIAG("[ready] TitleMap detected — still waiting.");
            continue;
        }

        // If validMapPaths is set, the map must match at least one entry
        if (!validMapPaths.empty())
        {
            bool ok = false;
            std::istringstream ss(validMapPaths);
            std::string entry;
            while (std::getline(ss, entry, ','))
            {
                size_t s2 = entry.find_first_not_of(" \t");
                size_t e2 = entry.find_last_not_of(" \t");
                if (s2 != std::string::npos) entry = entry.substr(s2, e2 - s2 + 1);
                if (!entry.empty() && afterMarker.find(entry) != std::string::npos)
                {
                    ok = true;
                    break;
                }
            }
            if (!ok)
            {
                LOG_DIAG("[ready] Map '%s' not in valid_map_paths — still waiting.",
                          afterMarker.c_str());
                continue;
            }
        }

        // [Logging rework] The second (and last) allowed BASIC line for
        // this wait — "Server ready after Ns".
        LOG_BASIC("Server ready after %u s", totalMs / 1000);
        return true;
    }

    LOG_WARN("[ready] %u s timeout reached — proceeding anyway.", g_cfg.readyTimeoutMs / 1000);
    return false;
}

// ── Ordered teardown ─────────────────────────────────────────────────────────
static void Shutdown()
{
    LOG_BASIC("IsleETUM shutdown initiated");

    ETUM::companion::g_skinAnimator.stop();   // before the registries it reads go away
    g_heartbeat.stop();
    g_logWatcher.stop();
    g_serverLogRelay.stop();
    g_modLogRelay.stop();
    ETUM::ice::g_iceClient.stop();   // started in Step 15b-2; join before teardown
    g_tcpServer.stop();
    UninstallHooks();

    ETUM::companion::g_companionServer.stop();
    ETUM::companion::g_playtimeAccrual.stop(); // before g_playerStore so its last onPointsChange() still enqueues cleanly
    g_playerStore.stop();

    WSACleanup();
    ProxyShutdown();

    LOG_BASIC("IsleETUM shutdown complete");
    log::shutdown();
}

// ── modMain — called on its own thread from DllMain ─────────────────────
DWORD WINAPI modMain(LPVOID lpParam)
{
    HMODULE hSelf = reinterpret_cast<HMODULE>(lpParam);

    // ── Step 1: DLL directory → config paths ─────────────────────────────────
    std::wstring dllDir = GetDllDirectory(hSelf);

    // ── Step 2: Early logger (BASIC, no file yet — path TBD after config) ────
    log::init(1, nullptr);

    LOG_BASIC("IsleETUM starting");
    LOG_DIAG("IsleETUM %s starting in: %ls", ISLE_ETUM_VERSION_STR, dllDir.c_str());

    // ── Step 3: Load config.ini + offsets.ini ──────────────────────────────
    if (!loadConfig(dllDir, g_cfg))
    {
        LOG_WARN("loadConfig failed — using all defaults");
    }

    // ── Step 4: Re-init logger at configured level + correct path ────────────
    log::init(g_cfg.debugLevel, g_cfg.logPath.c_str());
    LOG_DIAG("IsleETUM %s config loaded — server='%ls' port=%d debugLevel=%d",
              ISLE_ETUM_VERSION_STR,
              g_cfg.serverName.c_str(),
              g_cfg.tcpPort,
              g_cfg.debugLevel);

    // Game struct layouts: built-in values, overridden by offsets.ini.
    ETUM::dino_restore::RegisterLayouts();
    ETUM::dino_apply::RegisterLayouts();
    ETUM::companion::RegisterMapZoneLayouts();
    ETUM::RegisterChatLayouts();
    ETUM::layouts::Load(g_cfg.paDir + L"\\offsets.ini");

    // ── Step 4b: Resolve feature toggle effective states ─────────
    // Must run after config load (needs g_cfg's raw per-feature flags) and
    // before ANY subsystem below is started/installed, since steps 12/13/15/16
    // now gate on the result. See mod_features.h for the full architecture;
    // only the three core roots + the two dependents with real runtime code
    // today (ChannelRouting is enforced client-side via GETCONFIG, so it is
    // resolved here for logging/consistency even though no server-side call
    // site guards on it yet) are wired to real config flags below — MySQL/
    // RCON/group-diet-automation/link-code/ETUMgroup entries resolve against
    // their existing config flags too, but have no runtime code to gate yet
    // (groundwork only, see bugfix plan for each).
    // MOVED: the resolve now happens after companion.ini has
    // loaded (Step 4c below), because most feature flags live there and
    // reading them here would have resolved every one of them against an
    // unloaded config. Every IsEnabled() query in this file is far later
    // than that, so nothing observes the gap.

    // ── Step 4c: Companion App config + subsystem init ───────────────────────
    ETUM::companion::loadCompanionConfig(dllDir, g_cfg.paDir, ETUM::companion::g_companionCfg);

    // ── Feature registry resolve ──────────────────────────────────────────
    // Runs here, not at Step 4b, because most of these flags live in
    // companion.ini which has only just loaded.
    //
    // Entries marked "no toggle yet" are hardcoded true: they are real
    // subsystems with no config flag of their own, so the registry gives
    // them the dependency cascade and its logging but not operator control.
    // Core Principle 1 wants that gap closed —.
    {
        using namespace ETUM::features;
        const auto& ccfg = ETUM::companion::g_companionCfg;

        // feature_toggle.ini is the single place an operator turns
        // anything on or off. It sits beside the other inis, and is
        // OPTIONAL: any feature it doesn't name falls back to the legacy
        // flag passed below, so an existing install behaves exactly as it
        // did before the file existed.
        // paDir, not dllDir — it sits beside config.ini, companion.ini and
        // offsets.ini in <dllDir>\TheIsleETUM\, which is where an operator
        // already looks.
        g_featureToggles.Load(g_cfg.paDir + L"\\feature_toggle.ini");

        // Second argument is the LEGACY value — what this feature resolved
        // to before feature_toggle.ini existed. `true` means the feature
        // never had a flag of its own, so on-unless-told-otherwise matches
        // its previous behaviour.
        auto want = [&](FeatureId id, bool legacy) {
            return g_featureToggles.Get(id, legacy);
        };

        std::array<bool, kFeatureCount> rawWanted{};
        // Core roots.
        rawWanted[(size_t)FeatureId::PresenceTracking]       = want(FeatureId::PresenceTracking, g_cfg.featurePresenceTracking);
        rawWanted[(size_t)FeatureId::ChatHook]               = want(FeatureId::ChatHook,         g_cfg.featureChatHook);
        rawWanted[(size_t)FeatureId::TcpServer]              = want(FeatureId::TcpServer,        g_cfg.featureTcpServer);
        rawWanted[(size_t)FeatureId::CompanionServer]        = want(FeatureId::CompanionServer,  ccfg.enabled);

        // VOIP-plan era.
        rawWanted[(size_t)FeatureId::ChannelRouting]         = want(FeatureId::ChannelRouting,         g_cfg.routingEnabled);
        rawWanted[(size_t)FeatureId::MySQLMirroring]         = want(FeatureId::MySQLMirroring,         false); // opt-in; see mod_config.h [data] note
        rawWanted[(size_t)FeatureId::RCON]                   = want(FeatureId::RCON,                   g_cfg.rconEnabled);

        // Built since the registry was written. The ones passing `true` had
        // no flag at all before — feature_toggle.ini is the first way to
        // turn them off.
        rawWanted[(size_t)FeatureId::SnapshotCapture]        = want(FeatureId::SnapshotCapture, true);
        rawWanted[(size_t)FeatureId::DinoStorage]            = want(FeatureId::DinoStorage,     true);
        rawWanted[(size_t)FeatureId::DinoRestore]            = want(FeatureId::DinoRestore,     true);
        rawWanted[(size_t)FeatureId::Skins]                  = want(FeatureId::Skins,           true);
        rawWanted[(size_t)FeatureId::AnimatedSkins]          = want(FeatureId::AnimatedSkins,   true);
        rawWanted[(size_t)FeatureId::Points]                 = want(FeatureId::Points,          true);
        rawWanted[(size_t)FeatureId::PointShop]              = want(FeatureId::PointShop,       true);
        rawWanted[(size_t)FeatureId::ContentCreators]        = want(FeatureId::ContentCreators, true);
        rawWanted[(size_t)FeatureId::KillFeed]               = want(FeatureId::KillFeed,        ccfg.killfeedEnabled);
        // Map — new parent, no prior flag, defaults true
        // (matching every other no-prior-flag entry in this file).
        rawWanted[(size_t)FeatureId::Map]                    = want(FeatureId::Map,             true);
        rawWanted[(size_t)FeatureId::MapZones]               = want(FeatureId::MapZones,        ccfg.mapZonesEnabled);
        rawWanted[(size_t)FeatureId::MapHeatmap]             = want(FeatureId::MapHeatmap,      ccfg.mapHeatmapEnabled);
        rawWanted[(size_t)FeatureId::MapParty]               = want(FeatureId::MapParty,        ccfg.mapPartyModeEnabled);
        // MapSpecies — previously read directly off
        // ccfg.mapSpeciesModeEnabled with no FeatureId/feature_toggle.ini
        // path at all; that raw value is now this feature's own legacy
        // fallback, same as every other map sub-feature above.
        rawWanted[(size_t)FeatureId::MapSpecies]             = want(FeatureId::MapSpecies,      ccfg.mapSpeciesModeEnabled);
        rawWanted[(size_t)FeatureId::Waypoints]              = want(FeatureId::Waypoints,       ccfg.waypointsEnabled);
        rawWanted[(size_t)FeatureId::LogRelay]               = want(FeatureId::LogRelay,        true);
        rawWanted[(size_t)FeatureId::Bans]                   = want(FeatureId::Bans,            true);
        rawWanted[(size_t)FeatureId::VOIP]                   = want(FeatureId::VOIP,            ccfg.voipEnabled);
        // AntiCheat removed from this registry entirely —
        // see mod_companion_credentials.cpp's kAntiCheatIpMatchEnabled.

        // Sub-toggles and notification/reward types — none of
        // these had any flag before feature_toggle.ini, so `true` (on
        // unless told otherwise) matches every other no-prior-flag entry
        // above.
        rawWanted[(size_t)FeatureId::PointShopStorageSlot]    = want(FeatureId::PointShopStorageSlot,    true);
        rawWanted[(size_t)FeatureId::PointShopSkinPreset]     = want(FeatureId::PointShopSkinPreset,     true);
        rawWanted[(size_t)FeatureId::PointShopCustomSkinSlot] = want(FeatureId::PointShopCustomSkinSlot, true);

        // EventRewards — new parent, no prior flag, defaults true.
        rawWanted[(size_t)FeatureId::EventRewards]            = want(FeatureId::EventRewards,            true);
        rawWanted[(size_t)FeatureId::RewardGrowthMilestone]   = want(FeatureId::RewardGrowthMilestone,   true);
        rawWanted[(size_t)FeatureId::NotifyGrowthMilestone]   = want(FeatureId::NotifyGrowthMilestone,   true);
        rawWanted[(size_t)FeatureId::RewardFullGrowth]        = want(FeatureId::RewardFullGrowth,        true);
        rawWanted[(size_t)FeatureId::NotifyFullGrowth]        = want(FeatureId::NotifyFullGrowth,        true);
        rawWanted[(size_t)FeatureId::RewardMutationRequirementUnlock] = want(FeatureId::RewardMutationRequirementUnlock, true);
        rawWanted[(size_t)FeatureId::NotifyMutationRequirementUnlock] = want(FeatureId::NotifyMutationRequirementUnlock, true);
        rawWanted[(size_t)FeatureId::RewardPrimeAchieved]     = want(FeatureId::RewardPrimeAchieved,     true);
        rawWanted[(size_t)FeatureId::NotifyPrimeAchieved]     = want(FeatureId::NotifyPrimeAchieved,     true);

        rawWanted[(size_t)FeatureId::VitalsWarnings]          = want(FeatureId::VitalsWarnings,          true);
        rawWanted[(size_t)FeatureId::VitalsWarningHunger]     = want(FeatureId::VitalsWarningHunger,     true);
        rawWanted[(size_t)FeatureId::VitalsWarningThirst]     = want(FeatureId::VitalsWarningThirst,     true);
        rawWanted[(size_t)FeatureId::VitalsWarningOxygen]     = want(FeatureId::VitalsWarningOxygen,     true);
        rawWanted[(size_t)FeatureId::VitalsWarningBlood]      = want(FeatureId::VitalsWarningBlood,      true);
        rawWanted[(size_t)FeatureId::VitalsWarningNutrient]   = want(FeatureId::VitalsWarningNutrient,   true);

        rawWanted[(size_t)FeatureId::PrimeConditionNotifications] = want(FeatureId::PrimeConditionNotifications, true);
        rawWanted[(size_t)FeatureId::PrimeCondition1]  = want(FeatureId::PrimeCondition1,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition2]  = want(FeatureId::PrimeCondition2,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition3]  = want(FeatureId::PrimeCondition3,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition4]  = want(FeatureId::PrimeCondition4,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition5]  = want(FeatureId::PrimeCondition5,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition6]  = want(FeatureId::PrimeCondition6,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition7]  = want(FeatureId::PrimeCondition7,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition8]  = want(FeatureId::PrimeCondition8,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition9]  = want(FeatureId::PrimeCondition9,  true);
        rawWanted[(size_t)FeatureId::PrimeCondition10] = want(FeatureId::PrimeCondition10, true);

        // MiscAdminTools — new leaf, no prior flag, defaults true.
        rawWanted[(size_t)FeatureId::MiscAdminTools] = want(FeatureId::MiscAdminTools, true);

        // CustomPrimeCondition: opt-in, it writes to the dinosaur's prime data.
        rawWanted[(size_t)FeatureId::CustomPrimeCondition] = want(FeatureId::CustomPrimeCondition, false);

        g_features.Resolve(rawWanted);
        ETUM::custom_prime::Load(g_cfg.paDir + L"\\custom_prime.ini");
    }

    // Right after feature resolve (so
    // IsEnabled(MySQLMirroring) reads the real operator setting, not a
    // pre-resolve default) and before PlayerStore::start()/any
    // registry's Load()/LoadOrSeed() below — so by the time any of those
    // connect and query, the tables already exist if this was able to
    // create them. See mod_mysql_autofill.h for the full design.
    ETUM::mysql::AutoFillSchemaIfNeeded(g_cfg.paDir + L"\\mysql\\schema.sql");

    // Previously passed ccfg.voipEnabled directly here —
    // companion.ini's raw, legacy [companion] voip_enabled setting,
    // completely bypassing feature_toggle.ini. g_features.Resolve() above
    // already folds feature_toggle.ini's override on top of that legacy
    // value into the correct effective VOIP state; this just wasn't using
    // it. Meant an operator setting voip=false in feature_toggle.ini had
    // zero effect on the companion app's hashSource selection — the
    // machine-hash fallback in SyncFromPresence()/effectiveSource (both
    // driven by m_voipEnabled, set from this one Init() call) is correct
    // and was already written for exactly this case; it just never
    // received the right value to act on.
    ETUM::companion::g_companionCredentials.Init(g_cfg.playersDir,
        ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::VOIP));
    ETUM::companion::g_companionValidation.Init(
        ETUM::companion::g_companionCfg.suspiciousActivityLogPath,
        ETUM::companion::g_companionCfg.reportsDir);

    // Field-level rules for the two new commands whose
    // client-supplied values actually need bounds/pacing checking.
    // ADMIN_ADJUST_POINTS.delta: generous bounds (±1,000,000/call) — this
    // is an admin-only command, so the bound exists to catch a fat-fingered
    // or malformed value, not to police a hostile admin. WATCH_HEARTBEAT.rate
    // uses Validate()'s per-player-per-rule pacing floor (minIntervalMs) to
    // reject heartbeats sent faster than the configured cadence would ever
    // produce; the actual numeric `value` passed at call time is a fixed
    // 1.0 sentinel (see handleWatchHeartbeat) since this rule only cares
    // about timing, not a bounded quantity.
    ETUM::companion::g_companionValidation.RegisterRule(
        { "ADMIN_ADJUST_POINTS.delta", -1'000'000.0, 1'000'000.0, 0 });
    ETUM::companion::g_companionValidation.RegisterRule(
        { "WATCH_HEARTBEAT.rate", -1e18, 1e18,
          ETUM::companion::g_companionCfg.watchHeartbeatIntervalSec * 1000 / 2 });

    ETUM::companion::g_companionAdmins.Reload(ETUM::companion::g_companionCfg.gameIniFullPath);

    // [RCON] Same Game.ini this DLL already resolved for AdminsSteamIDs —
    // bRconEnabled/RconPort/RconPassword live in the same file, different
    // section. See mod_rcon_client.h.
    ETUM::rcon::g_rconClient.Reload(ETUM::companion::g_companionCfg.gameIniFullPath);

    // [Bans] bans.ndjson lives in data\misc\ (moved there — was
    // alongside companion.ini/reports\/players\ directly under paDir).
    ETUM::companion::g_companionBans.Load(ETUM::companion::g_companionCfg.bansPath);

    // affiliates\ folder — load existing *.ini entries,
    // seeding the example_creator.ini template on a genuinely empty first
    // run. Cheap and synchronous; no reason to defer this past config load.
    ETUM::companion::g_companionAffiliates.LoadOrSeed(ETUM::companion::g_companionCfg.affiliatesDir);

    // party_codes.json — same
    // load-at-startup shape as g_companionBans just above.
    ETUM::companion::g_partyCodes.Load(ETUM::companion::g_companionCfg.partyCodesFile);

    // skins\ folder (Presets\/Content_Creators\/Legacy\) —
    // same LoadOrSeed shape as affiliates\ above, one .ini per
    // admin-defined skin preset. See mod_dino_skins.h.
    ETUM::companion::g_skinPresets.LoadOrSeed(ETUM::companion::g_companionCfg.skinsDir);

    // ── Step 5: Winsock ───────────────────────────────────────────────────────
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        LOG_ERR("WSAStartup failed: %d", WSAGetLastError());
        return 1;
    }

    // ── Step 6: Init version.dll proxy (forward exports to System32) ─────────
    if (!ProxyInit())
    {
        LOG_WARN("ProxyInit failed — version.dll exports may not forward correctly");
    }

    // ── Step 7: Player store ──────────────────────────────────────────────────
    g_playerStore.start(g_cfg.playersDir);

    // ── Step 7b: Wire presence-link events into per-player persistence ───────
    // linkedWithoutIp is read at the moment the callback fires (not passed
    // in) since PresenceRegistry has already committed the link by then.
    g_presence.setLinkCallback([](const std::wstring& steamId, const std::string& hash) {
        g_playerStore.onMumbleLink(steamId, hash, g_presence.isLinkedWithoutIp(steamId));
        // [Logging rework] The ONE BASIC line for a successful Mumble
        // link, fired exactly once per link event (setLinkCallback is only
        // invoked from tryLink_locked's success paths, never from WAIT/pending).
        LOG_BASIC("%ls linked", steamId.c_str());
        });

    // ── Step 7c: Wire the single evictNow() teardown point (Bug 3) ───────────
    // Fires exactly once per real disconnect, regardless of which upstream
    // signal (log watcher, K2_OnLogout, TTL fallback) actually triggered
    // evictNow(). This replaces the old pattern of each call site
    // independently touching g_snapshots/g_playerStore. Bug 6's Mumble-side
    // teardown and Bug 5's disconnect-triggered capture both hang off this
    // same callback going forward.
    g_presence.setEvictCallback([](const PlayerRecord& lastKnown, const char* reason,
                                    bool safeLogged) {
        g_snapshots.remove(lastKnown.steamId64);
        // Drop their heatmap trail too. Observe() clears on death, but a
        // clean disconnect never sets isAlive=false — without this a player
        // who logs off keeps contributing to the density of wherever they
        // last walked, indefinitely.
        ETUM::companion::g_heatmap.Clear(lastKnown.steamId64);
        g_playerStore.onDisconnect(lastKnown.steamId64, safeLogged);
        // Reset login/timer trigger state so a
        // reconnecting player gets a fresh "login" capture next time,
        // rather than resuming stale state from their previous session.
        ETUM::dino_restore::ClearCaptureTrack(lastKnown.steamId64);
        // Same reconnect-hygiene
        // reasoning as ClearCaptureTrack above — a reconnecting player
        // shouldn't be auto-routed into a group channel because of a
        // preference they set two sessions ago.
        ETUM::group_channel_prefs::ClearPref(lastKnown.steamId64);
        LOG_DIAG("[evictNow callback] %ls torn down (reason=%s wasLinked=%d)",
                 lastKnown.steamId64.c_str(), reason, (int)lastKnown.isLinked);
        });

    // ── Step 8: Derive log path, register callbacks, start LogWatcher ─────────
    // The log path is shared by both the LogWatcher (disconnect/join detection)
    // and WaitForServerReady (startup gate). Derive it once here.
    //
    // DLL is at:  TheIsle\Binaries\Win64\version.dll
    // Log is at:  TheIsle\Saved\Logs\TheIsle.log
    // Path:       Win64\..\..\ = TheIsle root, then Saved\Logs\TheIsle.log
    const std::wstring serverLogPathW = DeriveServerLogPath(dllDir);

    {
        // ── Disconnect callback ───────────────────────────────────────────────
        // This is the CONFIRMED-WORKING, primary disconnect signal.
        // Routes through evictNow() — the single authoritative teardown point
        // that also emits the one BASIC "<player> left" line (inside
        // evictNow() itself), so this callback does not log at BASIC at all
        // any more. species/gender/growth/safelogged detail is genuinely
        // useful but belongs at DIAG per the logging rework.
        g_logWatcher.setCallback([](const DisconnectInfo& info) {
            LOG_DIAG("LogWatcher: DISCONNECT confirmed — steam=%ls species=%s "
                      "growth=%.4f safelogged=%d",
                      info.steamId.c_str(),
                      info.species.c_str(),
                      info.growth,
                      (int)info.safeLogged);

            g_presence.evictNow(info.steamId, "logwatcher", info.safeLogged);
        });

        // ── Join callback ─────────────────────────────────────────────────────
        // Fires when the server log confirms a player joined (before SetAdminCred
        // fires). Used as an early-warning / cross-check signal. We do NOT touch
        // the presence registry here — that happens in OnSetAdminCred once the
        // controller pointer is available, and that is also where the single
        // BASIC "<player> connected" line is emitted (gated on isNew) — this
        // join-detection line is purely a DIAG-level cross-check that the log
        // pipeline is alive, not a second connect event.
        //
        // Confirmed log format ( / mod_logwatcher.h):
        //   [date][frame]LogTheIsleJoinData: [ts] Name(nick) [SteamID64]
        //   Joined The Server. Save file found Dino: BP_Tyrannosaurus_C,
        //   Gender: Male, Growth: 0.250000
        g_logWatcher.setJoinCallback([](const JoinInfo& info) {
            LOG_DIAG("LogWatcher: JOIN confirmed — steam=%ls dino=%s gender=%s "
                      "growth=%.4f | SetAdminCred hook should fire within seconds",
                      info.steamId.c_str(),
                      info.dinoClass.c_str(),
                      info.gender.c_str(),
                      info.growth);
            // No further action here: SetAdminCred fires imminently and will
            // call g_presence.onConnect() with the full controller pointer.
        });

        // The game writes a complete LogTheIsleKillData line for
        // every death. This is the kill feed's SECONDARY source — the
        // ApplyDamage hook remains primary. It exists to cover the one
        // confirmed gap in that hook: some AI attack paths never reach it,
        // so an AI kill can arrive with no cached hit at all.
        //
        // Runs on the logwatcher thread, so it does the minimum: translate
        // the parsed line into a Combatant and file it. The death edge
        // claims it up to 5s later.
        g_logWatcher.setKillCallback([](const KillInfo& info) {
            ETUM::killfeed::Combatant killer;
            killer.steamId64 = info.killerSteamId;
            killer.isPlayer  = !info.killerSteamId.empty();
            killer.species   = std::wstring(info.killerSpecies.begin(), info.killerSpecies.end());
            // An AI has no name of its own, so its species is its label —
            // the same convention FormatHowDied expects. A player killer's
            // display name isn't in the kill line, so it's resolved from the
            // player store.
            killer.name = killer.isPlayer
                ? ETUM::killfeed::ToWideName(
                      ETUM::killfeed::ResolvePlayerName(info.killerSteamId))
                : killer.species;

            ETUM::killfeed::LoggedKill lk;
            lk.killer     = killer;
            lk.victimName = std::wstring(info.victimName.begin(), info.victimName.end());
            ETUM::killfeed::RecordLoggedKill(info.victimSteamId, lk);
        });

        // LogWatcher::threadFunc loops indefinitely in Phase 1 waiting for the
        // file to appear, so passing a path that doesn't exist yet is fine — it
        // retries every 2 seconds until the file shows up.
        g_logWatcher.start(serverLogPathW);
        LOG_DIAG("LogWatcher started — watching: %ls", serverLogPathW.c_str());

        // ── Server Log / Mod Log relay ───────────────────────────────────
        // Independent of LogWatcher above — this tails
        // the same file for generic raw-line relay to admin companion
        // sessions, LogWatcher tails it for Join/Left parsing. Both can
        // safely read the same file concurrently (FILE_SHARE_READ|WRITE|DELETE
        // on this side). Gated on LogRelay now — there's nothing for an
        // admin client to subscribe TO without CompanionServer either, but
        // that's already covered by LogRelay's own dependency edge
        // (mod_features.cpp), so checking LogRelay alone is enough here.
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::LogRelay)) {
            LOG_BASIC("LogRelay feature disabled — server/mod log tailing NOT started. "
                      "Admin Server Log/Mod Log/Mixed Log panels will show nothing.");
        } else {
            g_serverLogRelay.start(serverLogPathW, "server");
            LOG_DIAG("Server log relay started — watching: %ls", serverLogPathW.c_str());

            // Mod's own log file — path already tracked in ETUM::log::g_logPath
            // once logging has been initialized (set during init, before this
            // point in Init()).
            g_modLogRelay.start(std::wstring(ETUM::log::g_logPath), "mod");
            LOG_DIAG("Mod log relay started — watching: %ls", ETUM::log::g_logPath);
        }
    }

    // ── WaitForServerReady ────────────────────────────────────────────────────
    // Block here until the server log shows "LoadMap complete" for a non-TitleMap.
    // This guarantees GUObjectArray is fully populated before we walk it in
    // OffsetScanner::FindNativeBodies(). Without this gate, the native-body
    // scan runs immediately after DLL injection (before the map has loaded)
    // and finds nothing, leaving every hook body address at 0.
    {
        const std::string validMapPaths; // empty = accept any non-TitleMap

        bool ready = WaitForServerReady(serverLogPathW, validMapPaths);
        if (!ready)
        {
            LOG_WARN("WaitForServerReady returned false — proceeding anyway "
                     "(hook FName resolution may fail if GUObjectArray is not yet populated).");
        }
        else
        {
            LOG_DIAG("Server ready — proceeding with hook installation.");
        }
    }

    // ── Step 10: Resolve image base, verify PE timestamp ───
    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    LOG_DIAG("Image base: 0x%llX", (unsigned long long)imageBase);

    // Verify PE timestamp. A mismatch means the game was updated and the values
    // in offsets.ini may be stale. Every native body address below is
    // re-derived at runtime by walking GUObjectArray and matching on FName, but
    // GObjects, FNameToString and ProcessEvent come from offsets.ini.
    //
    // On a mismatch the automatic update (config.ini [offsets] auto_update)
    // tries to refresh offsets.ini from UE4SS.log and UE4SS_ObjectDump.txt,
    // then the offsets are re-read. See mod_offset_updater.h for its rules.
    uint32_t peBuild = OffsetScanner::ReadPETimestamp(imageBase);
    if (peBuild != g_cfg.offsets.pe_timestamp)
    {
        LOG_WARN("PE timestamp mismatch: got 0x%08X, config has 0x%08X. "
                 "Offsets may be stale.",
                 peBuild, g_cfg.offsets.pe_timestamp);
        if (g_cfg.autoUpdateOffsets)
        {
            if (ETUM::offsetupdate::TryAutoUpdate(g_cfg.paDir, peBuild))
            {
                reloadOffsets(g_cfg);
                ETUM::layouts::Load(g_cfg.paDir + L"\\offsets.ini");
                LOG_BASIC("offsets.ini updated automatically and re-read (new pe_timestamp=0x%08X).",
                          g_cfg.offsets.pe_timestamp);
            }
        }
        else
        {
            LOG_BASIC("Automatic offsets update is off (config.ini [offsets] auto_update). "
                      "Update offsets.ini by hand or with UpdateOffsets.bat.");
        }
    }
    else
    {
        LOG_DIAG("PE timestamp OK: 0x%08X", peBuild);
    }

    // Wait for GUObjectArray to actually be populated before walking it in
        // FindNativeBodies(). GEngine is not tracked/needed — see
        // WaitForObjectArrayReady's comment.
    if (!WaitForObjectArrayReady(imageBase, 15000))
    {
        LOG_ERR("GUObjectArray never became populated — cannot resolve hook "
            "bodies. Exiting.");
        Shutdown();
        return 1;
    }

    // ── Step 11: Resolve native body addresses for every hooked UFunction ────
    // OffsetScanner::FindNativeBodies() walks GUObjectArray ONCE and resolves
    // the native C++ body address (UFunction+0xD8) for SetAdminCred,
    // UpdateChat, and GetChatMessage into g_scanResults. Camera-manager
    // UFunctions (ServerUpdateCamera etc.) are no longer scanned for — ETUM
    // listener orientation comes from AController::ControlRotation instead
    // (mod_heartbeat.cpp). WaitForServerReady() already blocked until LoadMap
    // completed, so GUObjectArray is fully populated — no additional sleep
    // needed here. g_scanResults.valid is true once SetAdminCred's body
    // specifically has been resolved (the primary hook); the others are
    // independent and may resolve, or not, without affecting that flag.
    int resolvedCount = OffsetScanner::FindNativeBodies(imageBase, g_scanResults);
    // "%d/5" was left over from when there were five targets; the log now
    // reads "resolved 23/5", which looks like a fault and isn't one.
    LOG_DIAG("FindNativeBodies: resolved %d scan targets "
              "(SetAdminCred=0x%llX UpdateChat=0x%llX GetChatMessage=0x%llX "
              "K2_OnLogout=0x%llX)",
              resolvedCount,
              (unsigned long long)g_scanResults.setAdminCredBody,
              (unsigned long long)g_scanResults.updateChatBody,
              (unsigned long long)g_scanResults.getChatMessageBody,
              (unsigned long long)g_scanResults.k2OnLogoutBody);

    // Offset health report. Written HERE — immediately after
    // the scan and before any hook is installed — so the file exists even
    // if a later install step takes the process down, which is exactly the
    // scenario where knowing which offsets resolved matters most.
    //
    // A file rather than an admin panel, deliberately: a panel needs a
    // running server, a live TCP listener and an authenticated admin, and a
    // bad offset can take out all three.
    ETUM::offset_report::WriteReport(g_scanResults,
        ETUM::companion::g_companionCfg.reportsDir);

    // ── Step 12: Install SetAdminCred hook — PRIMARY, must succeed ───────────
    // Confirmed firing live. If this
    // fails (e.g. game patched and the native body wasn't found), players
    // will not link, but we keep the process alive rather than exiting —
    // TCP/logging/diagnostics remain useful for troubleshooting, and
    // refreshing offsets.ini + a restart is the actual fix.
    //
    // Gated behind the PresenceTracking core root — disabling it
    // via config.ini's [features] presence_tracking = false skips this hook
    // entirely (e.g. for an isolated TCP-connectivity smoke test).
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::PresenceTracking))
    {
        LOG_BASIC("PresenceTracking feature disabled via config — SetAdminCred hook "
                  "NOT installed. Players will never link.");
    }
    else if (g_scanResults.setAdminCredBody)
    {
        if (!InstallSetAdminCredHook(g_scanResults.setAdminCredBody))
        {
            LOG_ERR("InstallSetAdminCredHook failed at 0x%llX — players will not link "
                    "until this is fixed.",
                    (unsigned long long)g_scanResults.setAdminCredBody);
        }
    }
    else
    {
        LOG_ERR("SetAdminCred native body not resolved — primary hook cannot install. "
                 "Players will not link. Check offsets.ini (see UPDATING_RVAS.md).");
    }

    // ── Step 13: Install chat hook — exactly ONE of UpdateChat/GetChatMessage ─
    // Selected by g_cfg.chatHook ("updatechat" or "getchatmessage"). Each is
    // its own independent native-body hook; InstallChatHook takes the body
    // address for whichever one was selected plus a bool telling it which
    // handler to bind (HookedUpdateChat vs HookedGetChatMessage).
    //
    // Gated behind the ChatHook core root.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::ChatHook))
    {
        LOG_BASIC("ChatHook feature disabled via config — chat hooks NOT installed. "
            "Chat logging and chat-heartbeat are unavailable.");
    }
    else
    {
        // [Chat logger bugfix] Install BOTH UpdateChat and GetChatMessage
        // native-body hooks at once, regardless of g_cfg.chatHook — that setting
        // now only picks which one writes to chat_log.txt/sessions.ndjson.
        // Both fire their own DIAG/TRACE parameter-validation logging (see
        // mod_chat_hook.cpp) so you can watch them fire side-by-side for the
        // same real chat event and confirm both are decoding it identically.
        LOG_DIAG("Resolved chat hook bodies: UpdateChat=0x%llX GetChatMessage=0x%llX (primary=%s)",
            (unsigned long long)g_scanResults.updateChatBody,
            (unsigned long long)g_scanResults.getChatMessageBody,
            g_cfg.chatHook.c_str());

        if (!InstallBothChatHooks(g_scanResults.updateChatBody, g_scanResults.getChatMessageBody))
        {
            LOG_WARN("InstallBothChatHooks: BOTH chat hooks failed to install — "
                "chat logging/heartbeat-via-chat disabled until fixed.");
        }
    }

    // ── Step 14: ServerUpdateCamera hook — REMOVED ────────────────────────────
    // No longer installed. ETUM listener orientation is read directly from
    // AController::ControlRotation in the position poll thread
    // (mod_heartbeat.cpp), so no camera-manager UFunction needs hooking.

    // ── Step 14b: Install K2_OnLogout hook ────────────────────────────────────
    // Was disabled — its
    // original purpose (a secondary disconnect signal) turned out
    // functionally useless, the log watcher already covers that case on
    // its own. Left wired rather than removed specifically because it
    // fires every server tick (confirmed by live testing, not the log
    // watcher's business) — exactly the frequent, safe game-thread
    // foothold the notification pump (mod_game_thread_pump.h) needed and
    // none of the action hooks (SetAdminCred/ApplyDamage/chat/etc.)
    // could provide: those only fire on their own triggering event, which
    // could be minutes away or never for an idle/grazing player. A
    // hunger/thirst/nutrient-low or zone-entry alert needs to land within
    // a second or two of the condition being true, not whenever the next
    // unrelated gameplay event happens to occur.
    if (!InstallK2OnLogoutHook(g_scanResults.k2OnLogoutBody))
    {
        LOG_WARN("InstallK2OnLogoutHook failed at 0x%llX — the notification pump has no "
                 "reliable per-tick drain point without it; queued notifications will only "
                 "run whenever one of the other hooks happens to fire (SetAdminCred/"
                 "ApplyDamage/chat/etc.), which could be minutes for an inactive player.",
                 (unsigned long long)g_scanResults.k2OnLogoutBody);
    }

    // ── Step 14d: Install RequestRespawn + AddSpawnRequest capture hooks ─────
    // (Admin Restore, ZoneName/CustomizerVtable capture) ─────────────────────
    // NO LONGER PURELY INVESTIGATIVE — this project's own restore feature now
    // actively DEPENDS on these captures being populated (CallRequestRespawn
    // and RestoreDinoFromSnapshot's own AddSpawnRequest buffer both use
    // g_capturedZoneNameObjectPtr/g_capturedCustomizerVtableRva instead of the
    // all-zero FText/vtable that caused every SEH fault earlier in this
    // investigation — see mod_hooks.h's own comments and's
    // "SpawnActor + Possess pivot" section for the full history). Both hooks
    // never block, delay, or modify a real spawn — pass through to the
    // original unconditionally regardless of what they log/capture.
    // AddSpawnRequest's hook is the more important of the two day-to-day: it
    // fires on EVERY spawn including a player's very first login, so the
    // capture no longer requires anyone to die and respawn first this
    // session — RequestRespawn's own hook is kept as a second, redundant
    // capture source (harmless, and covers the same data either way).
    //
    // Load any previously-persisted capture FIRST, before installing either
    // hook — makes a prior server session's capture available immediately,
    // without needing to wait for a live spawn this session at all. See
    // LoadCapturedSpawnRvas's own comment (mod_hooks.h) for why RVAs
    // (not raw absolute pointers) are safe to persist and reuse across
    // restarts.
    ETUM::LoadCapturedSpawnRvas(g_cfg.paDir);

    // Admin Restore, ZoneName startup seed — "no manual steps for the
    // player" requirement Calls the real UKismetTextLibrary::
    // Conv_StringToText once, right here, to get ZoneName's captured
    // pointer from a genuine engine call instead of waiting on a live
    // player respawn. Placed after LoadCapturedSpawnRvas (mirrors that
    // call's own "make this available immediately, before any hook has
    // fired" intent) and after FindNativeBodies above (needs
    // g_scanResults.convStringToTextFuncObj/saveManagerCDO already
    // resolved). Safe no-op with a clear warning log if either wasn't
    // resolved this session — see SeedZoneNameObjectPtrFromEngine's own
    // comment (mod_hooks.cpp) for the full rationale and fallback behavior.
    ETUM::SeedZoneNameObjectPtrFromEngine();

    if (!InstallRequestRespawnHook(g_scanResults.requestRespawnBody))
    {
        LOG_WARN("InstallRequestRespawnHook failed at 0x%llX — RequestRespawn's real "
                 "parameter layout will not be observable this session.",
                 (unsigned long long)g_scanResults.requestRespawnBody);
    }
    if (!InstallAddSpawnRequestHook(g_scanResults.addSpawnRequestBody))
    {
        LOG_WARN("InstallAddSpawnRequestHook failed at 0x%llX — the ZoneName/CustomizerVtable "
                 "capture will depend entirely on RequestRespawn's own hook (i.e. will require a "
                 "player death/respawn) instead of firing on every spawn including first logins.",
                 (unsigned long long)g_scanResults.addSpawnRequestBody);
    }

    // ── Step 14b-2: ApplyDamage (kill feed, primary attribution) ──────────────
    // The kill feed has TWO sources and this is the primary one. The
    // server-log kill record (registered as a LogWatcher callback in Step 8)
    // is the fallback that covers the AI attack paths this hook misses.
    if (ETUM::companion::g_companionCfg.killfeedEnabled)
    {
        if (!InstallApplyDamageHook(g_scanResults.applyDamageBody))
        {
            LOG_WARN("InstallApplyDamageHook failed at 0x%llX — attribution falls back to the "
                     "server-log kill records alone.",
                     (unsigned long long)g_scanResults.applyDamageBody);
        }
    }
    else
    {
        LOG_BASIC("[KillFeed] Disabled via companion.ini ([killfeed] enabled=false) — "
                  "ApplyDamage hook NOT installed and kill lines are not parsed.");
    }

    // ── Step 14c: GetCharacterData — REMOVED, was never a hook install ──────
    // Confirmed by live testing that hooking this never fires (engine calls
    // the real C++ implementation directly, bypassing reflected UFunction
    // dispatch). dino restore Track B now calls this function itself
    // via ProcessEvent instead — see mod_dino_restore.cpp's
    // CallAndCaptureNow, triggered from mod_heartbeat.cpp on login/timer/
    // death. No install step needed; g_scanResults.getCharacterDataFuncObj
    // and g_scanResults.saveManagerCDO (resolved during FindNativeBodies
    // above) are all that path needs.

    // ── Step 15: TCP server ───────────────────────────────────────────────────
    // Gated behind the TcpServer core root.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::TcpServer))
    {
        LOG_BASIC("TcpServer feature disabled via config — TCP server NOT started. "
                  "Mumble plugin connectivity (linking, GETCONFIG, GETPOS) is unavailable.");
    }
    else if (!g_tcpServer.start(g_cfg.tcpBindAddress,
                           static_cast<uint16_t>(g_cfg.tcpPort),
                           g_cfg.tcpMaxConnections,
                           g_cfg.tcpConnectionTimeout))
    {
        LOG_ERR("TCP server failed to start on port %d — ETUM linking disabled.",
                g_cfg.tcpPort);
        // Continue running — mod still reads positions and logs, just no
        // Mumble plugin communication.
    }

    // ── Step 15b: Companion App TCP server ────────────────────────────────────
    // Now gated through the feature registry, not just
    // the raw companion.ini flag directly — g_companionCfg.enabled feeds
    // rawWanted[CompanionServer] above (see the Resolve() block), so this
    // is equivalent for an operator who has never touched
    // feature_toggle.ini, and respects an override there for one who has.
    // Previously this checked g_companionCfg.enabled alone, which meant
    // feature_toggle.ini's companion_server key had no effect at all —
    // exactly the "toggle reaches the registry but not the subsystem's
    // call site" gap's standing instructions call out.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::CompanionServer)) {
        LOG_BASIC("CompanionServer feature disabled — not starting. Companion App connectivity "
                  "(points, shop, skins, admin tools) is unavailable.");
    }
    else if (!ETUM::companion::g_companionServer.start(
        ETUM::companion::g_companionCfg.bindAddress,
        static_cast<uint16_t>(ETUM::companion::g_companionCfg.port),
        ETUM::companion::g_companionCfg.maxConnections,
        ETUM::companion::g_companionCfg.connectionTimeoutSec))
    {
        LOG_ERR("Companion server failed to start on port %d — Companion App connectivity disabled.",
            ETUM::companion::g_companionCfg.port);
    }

    // ── Step 15b-2: Ice client ───────────────────────────────────────────────
    // Starts the Ice client that host publish, group channels and
    // obfuscation depend on.
    //
    // The gate matches mod_ice_client.h's own documented rule: a blank
    // ice_host WITH auto_connect off means never attempt Ice at all.
    // Otherwise the client's own resolveIceHost() handles discovery.
    if (!g_cfg.iceAutoConnect && g_cfg.iceHost.empty()) {
        LOG_BASIC("[IceClient] Not started — config.ini [mumble] has auto_connect=false "
                  "and a blank ice_host, which means Ice is disabled entirely.");
    }
    else if (!ETUM::ice::g_iceClient.start()) {
        LOG_WARN("[IceClient] start() failed — Mumble-side features that need Ice "
                 "(host publish, group channels) will stay inert.");
    }
    else
    {
        // Both self-drive off IceClient's own
        // onConnected() callback (documented in their own headers as "call
        // once during startup"), so registering them here is the entire
        // integration — no per-tick call site needed for either.
        //
        // group_channels is not wired here: it needs live per-tick GroupId
        // data (see the heartbeat loop), not a one-shot registration.
        ETUM::ice::host_publish::RegisterWithIceClient();
        ETUM::ice::channel_bootstrap::RegisterWithIceClient();
        ETUM::ice::g_iceClient.onConnected([]() {
            ETUM::ice::obfuscation::StartSelfHealTimer();
        });
    }

    // ── Step 15c: Playtime point-accrual thread ────────────
    // Independent of whether the companion server itself started — playtime
    // accrual is driven purely by PresenceRegistry (game-server presence),
    // not by any companion session being connected, so it still has value
    // even if every player is currently using the app-less game client.
    ETUM::companion::g_playtimeAccrual.start(
        ETUM::companion::g_companionCfg.playtimeAccrualTickSec,
        ETUM::companion::g_companionCfg.playtimeIntervalMinutes,
        ETUM::companion::g_companionCfg.pointsPerPlaytimeInterval);

    // ── Step 16: Heartbeat + position poll thread ─────────────────────────────
    // HeartbeatThread also drains the game-thread call queue on its own
    // 15-second cycle now (see mod_heartbeat.cpp / QueuePresenceEviction) —
    // no hook callback drives that any more.
    //
    // The heartbeat thread's primary job (presence TTL eviction +
    // controller re-validation) is part of the PresenceTracking root's own
    // implementation, so it is gated the same way rather than getting its
    // own toggle — disabling PresenceTracking without also stopping this
    // thread would leave position-poll/eviction logic running against a
    // registry nothing is ever populating.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::PresenceTracking))
    {
        LOG_DIAG("PresenceTracking feature disabled — heartbeat/position-poll thread "
                 "NOT started (nothing would populate the presence registry it walks).");
    }
    else
    {
        g_heartbeat.start(g_cfg.positionPollMs, g_cfg.refreshIntervalSec);
    }

    // Idle (and cheap) unless somebody has an animated skin applied - see
    // mod_skin_animation.cpp. Needs presence, same as auto-reapply.
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::AnimatedSkins))
        ETUM::companion::g_skinAnimator.start();

    // ── Step 17: Mark running ─────────────────────────────────────────────────
    g_running.store(true, std::memory_order_release);
    LOG_BASIC("IsleETUM fully started — listening on port %d, polling every %dms",
              g_cfg.tcpPort, g_cfg.positionPollMs);

    // ── Run until shutdown ────────────────────────────────────────────────────
    // This thread can simply park here. All real work happens on dedicated threads.
    while (g_running.load(std::memory_order_relaxed))
    {
        uint64_t now = GetTickCount64();
        static uint64_t lastAdminReload = 0;
        if (now - lastAdminReload > (uint64_t)ETUM::companion::g_companionCfg.adminListReloadSec * 1000ULL) {
            lastAdminReload = now;
            ETUM::companion::g_companionAdmins.Reload(ETUM::companion::g_companionCfg.gameIniFullPath);
            // Same cadence as AdminsSteamIDs — RconPassword/RconPort live
            // in the same Game.ini and are just as likely to change on an
            // operator edit + save without a full server restart.
            ETUM::rcon::g_rconClient.Reload(ETUM::companion::g_companionCfg.gameIniFullPath);
        }
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }

    // ── Step 18: Ordered teardown ─────────────────────────────────────────────
    Shutdown();
    return 0;
}

} // namespace ETUM
