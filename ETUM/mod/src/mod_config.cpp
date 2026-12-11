// mod_config.cpp — IsleETUM mod configuration loader
//
// Loads config.ini and offsets.ini from <dllDir>\TheIsleETUM\.
//         All missing keys fall back to InjConfig defaults — the mod starts
//         correctly even if the user hasn't placed config.ini yet.
//
// loadConfig() is called once from modMain before any threads start.
//         reloadOffsets() re-reads offsets.ini after the automatic update
//         (mod_offset_updater.h) has rewritten it.
//
// LOG_WARN always emits. LOG_BASIC/DIAG only emit when debug_level > 0.
// The logger must be initialised BEFORE calling loadConfig() so that path
// diagnostics are available; loadConfig() re-initialises the logger with
// the correct level after reading it from the file.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "mod_config.h"
#include <algorithm>
#include "mod_ini_reader.h"
#include "mod_logger.h"
#include "mod_build_id.h"

namespace ETUM {

// ── Helper: build TheIsleETUM path ───────────────────────────────────────────────

static std::wstring paPath(const std::wstring& dllDir, const wchar_t* rel)
{
    return dllDir + L"\\" + ISLE_ETUM_FOLDER + L"\\" + rel;
}

// ── Load config.ini ───────────────────────────────────────────────────────────────

static void loadETUMIni(const std::wstring& iniPath, InjConfig& cfg)
{
    ini::IniReader r;
    if (!r.load(iniPath)) {
        LOG_WARN("config.ini not found at path — using all defaults: %ls", iniPath.c_str());
        return;
    }
    LOG_DIAG("Loaded config.ini from %ls", iniPath.c_str());

    // [server]
    {
        auto ws = r.getWString("server", "server_name", L"My Evrima Server");
        if (!ws.empty()) cfg.serverName = ws;

        auto id = r.getString("server", "server_id", "isle_evrima_main");
        if (!id.empty()) cfg.serverId = id;

        cfg.gamePort         = (int)r.getInt  ("server", "game_port",          7778);
        auto ip = r.getString("server", "server_external_ip", "0.0.0.0");
        if (!ip.empty()) cfg.serverExternalIp = ip;
    }

    // [tcp]
    {
        cfg.tcpPort             = (int)r.getInt  ("tcp", "port",               27020);
        auto bind = r.getString("tcp", "bind_address", "0.0.0.0");
        if (!bind.empty()) cfg.tcpBindAddress = bind;
        cfg.tcpMaxConnections   = (int)r.getInt  ("tcp", "max_connections",     600);
        cfg.tcpConnectionTimeout= (int)r.getInt  ("tcp", "connection_timeout",   30);

        // Previously hardcoded (10s sweep interval; unconditional
        // local/private-IP test normalization) with no config key at all —
        // found during the full config-externalization audit.
        cfg.tcpSweepIntervalSec      = (int)r.getInt("tcp", "sweep_interval_sec",         10);
        cfg.tcpNormalizeLocalTestIps = r.getBool("tcp", "normalize_local_test_ips",      true);
    }

    // [proximity]
    {
        cfg.paMinDist  = (float)r.getFloat("proximity", "pa_min_dist",    5.0);
        cfg.paMaxDist  = (float)r.getFloat("proximity", "pa_max_dist",  500.0);
        cfg.paBloom    = (float)r.getFloat("proximity", "pa_bloom",       0.5);
    }

    // [audio]
    {
        auto mode = r.getString("audio", "camera_mode", "boom");
        if (mode == "basic" || mode == "boom" || mode == "advanced_boom") {
            cfg.cameraMode = mode;
        }
        else {
            LOG_WARN("config.ini [audio] camera_mode='%s' invalid — must be "
                "'basic', 'boom', or 'advanced_boom'; defaulting to 'boom'", mode.c_str());
            cfg.cameraMode = "boom";
        }
        cfg.fixedBoomDistance = (float)r.getFloat("audio", "boom_distance", 300.0);
        cfg.cameraBoomHeightOffset = (float)r.getFloat("audio", "camera_boom_height_offset", 80.0);
    }

    // [channels]
    {
        cfg.routingEnabled = r.getBool("channels", "routing_enabled", true);
        auto ac = r.getString("channels", "alive_channel",        "EVRIMA Alive");
        auto dc = r.getString("channels", "dead_channel",         "EVRIMA Dead");
        auto gc = r.getString("channels", "global_channel",       "EVRIMA Global");
        auto gp = r.getString("channels", "group_channel_prefix", "EVRIMA Group-");
        if (!ac.empty()) cfg.aliveChannel        = ac;
        if (!dc.empty()) cfg.deadChannel         = dc;
        if (!gc.empty()) cfg.globalChannel       = gc;
        if (!gp.empty()) cfg.groupChannelPrefix  = gp;
        cfg.routingIntervalSec = (float)r.getFloat("channels", "routing_interval_sec", 2.0);


        // Channel passwords. Read via getString (not logged anywhere
        // in this function or elsewhere) — matches the existing
        // mysql_password/rcon_password handling pattern in this same file.
        cfg.channelPassword       = r.getString("channels", "channel_password",        "");
        cfg.aliveChannelPassword  = r.getString("channels", "alive_channel_password",   "");
        cfg.deadChannelPassword   = r.getString("channels", "dead_channel_password",    "");
        cfg.globalChannelPassword = r.getString("channels", "global_channel_password",  "");
        cfg.groupChannelPassword  = r.getString("channels", "group_channel_password",   "");
    }

    // [presence]
    {
        cfg.presenceTtlSec     = (int)r.getInt  ("presence", "presence_ttl_sec",    180);
        cfg.refreshIntervalSec = (int)r.getInt  ("presence", "refresh_interval_sec",  15);
        cfg.positionPollMs     = (int)r.getInt  ("presence", "position_poll_ms",      50);
        cfg.ipLinkTimeoutSec   = (int)r.getInt  ("presence", "ip_link_timeout_sec",   60);
    }

    // [chat]
    {
        // In-code fallback (used when config.ini has no [chat] section
        // or no chat_hook key at all) flipped from "updatechat" to
        // "getchatmessage" — matches InjConfig::chatHook's new default in
        // mod_config.h. GetChatMessage is confirmed-safe and, as of the
        // Bug 4 fix in mod_chat_hook.cpp, now decodes real message content
        // and dedupes on that content rather than steamId-only.
        auto hook = r.getString("chat", "chat_hook", "getchatmessage");
        if (!hook.empty()) cfg.chatHook = hook;
        cfg.chatLog = r.getBool("chat", "chat_log", true);

        // Previously a compile-time constexpr in mod_chat_hook.cpp
        // with no config key at all — found during the full
        // config-externalization audit alongside the presence_ttl_sec gap.
        cfg.chatDedupWindowMs           = (int)r.getInt("chat", "dedup_window_ms",            400);
        cfg.chatDedupCleanupIntervalSec = (int)r.getInt("chat", "dedup_cleanup_interval_sec",   60);
    }

    // [data]
    {
        cfg.playerDataEnabled   = r.getBool  ("data", "player_data_enabled",    true);
        // mysql_enabled / sessions_mysql / player_data_mysql /
        // position_stream_mysql all removed — MySQL on/off
        // lives purely in feature_toggle.ini now (FeatureId::MySQLMirroring).

        auto mh = r.getString("data", "mysql_host",     "localhost");
        auto mu = r.getString("data", "mysql_user",     "ETUM");
        auto mp = r.getString("data", "mysql_password", "");
        auto md = r.getString("data", "mysql_database", "isle_ETUM");
        if (!mh.empty()) cfg.mysqlHost     = mh;
        if (!mu.empty()) cfg.mysqlUser     = mu;
        cfg.mysqlPassword = mp;         // may be empty — that's fine
        if (!md.empty()) cfg.mysqlDatabase = md;
        cfg.mysqlPort = (int)r.getInt("data", "mysql_port", 3306);

        // "blob" | "wide" — see InjConfig::snapshotStorageMode's own comment.
        auto ssm = r.getString("data", "snapshot_storage_mode", "blob");
        cfg.snapshotStorageMode = (ssm == "wide") ? "wide" : "blob"; // unrecognized -> blob, not a silent typo trap
    }

    // [rcon]
    {
        cfg.rconEnabled         = r.getBool  ("rcon", "rcon_enabled",            false);
        auto rh = r.getString("rcon", "rcon_host",     "127.0.0.1");
        auto rp = r.getString("rcon", "rcon_password", "");
        if (!rh.empty()) cfg.rconHost = rh;
        cfg.rconPassword = rp;
        cfg.rconPort             = (int)r.getInt("rcon", "rcon_port",              8888);
        cfg.rconSyncIntervalSec  = (int)r.getInt("rcon", "rcon_sync_interval_sec",   60);
        // Defaults assume RCON on localhost; a remote or
        // high-latency RCON needs more room.
        cfg.rconConnectTimeoutMs    = (int)r.getInt("rcon", "rcon_connect_timeout_ms",     1500);
        cfg.rconAuthTimeoutMs       = (int)r.getInt("rcon", "rcon_auth_timeout_ms",         500);
        cfg.rconPerRecvTimeoutMs    = (int)r.getInt("rcon", "rcon_recv_timeout_ms",         400);
        cfg.rconOverallRecvBudgetMs = (int)r.getInt("rcon", "rcon_recv_budget_ms",         2000);
    }

    // [mumble] — groundwork (Ice connection,
    // in-process — see mod_ice_client.h). iceSecret/icePayloadCipherKey are
    // read via getString only, same never-logged handling as
    // mysql_password/rcon_password above.
    {
        cfg.iceHost        = r.getString("mumble", "ice_host", "");
        cfg.icePort        = (int)r.getInt("mumble", "ice_port", 6502);
        cfg.iceSecret      = r.getString("mumble", "ice_secret", "");
        cfg.iceAutoConnect = r.getBool("mumble", "auto_connect", true);

        cfg.iceObfuscateDescription          = r.getBool("mumble", "obfuscate_description", true);
        cfg.iceObfuscationRecheckIntervalSec = (int)r.getInt("mumble", "obfuscation_recheck_interval_sec", 300);

        cfg.icePayloadCipherEnabled = r.getBool("mumble", "payload_cipher_enabled", true);
        cfg.icePayloadCipherKey     = r.getString("mumble", "payload_cipher_key", "ChangeMe123");
    }

    // [logging] — read last so we know the correct level before any LOG calls below
    {
        cfg.debugLevel = (int)r.getInt("logging", "debug_level", 1);
    }

    // [offsets]
    {
        cfg.autoUpdateOffsets = r.getBool("offsets", "auto_update", true);
    }

    // [startup] and [threading]
    {
        cfg.readyTimeoutMs             = (uint32_t)std::max<int64_t>(r.getInt("startup", "ready_timeout_ms", cfg.readyTimeoutMs), 1000);
        cfg.readyPollMs                = (uint32_t)std::max<int64_t>(r.getInt("startup", "ready_poll_ms", cfg.readyPollMs), 100);
        cfg.readyHeartbeatMs           = (uint32_t)std::max<int64_t>(r.getInt("startup", "ready_heartbeat_ms", cfg.readyHeartbeatMs), 1000);
        cfg.readyFileMissingFallbackMs = (uint32_t)std::max<int64_t>(r.getInt("startup", "ready_file_missing_fallback_ms", cfg.readyFileMissingFallbackMs), 1000);
        cfg.gameThreadMaxQueued        = (uint32_t)std::max<int64_t>(r.getInt("threading", "game_thread_max_queued", cfg.gameThreadMaxQueued), 1);
    }

    // [log_patterns]
    {
        cfg.readyMarker       = r.getString("log_patterns", "ready_marker",        cfg.readyMarker);
        cfg.killLogMarker     = r.getString("log_patterns", "kill_log_marker",     cfg.killLogMarker);
        cfg.killSeparator     = r.getString("log_patterns", "kill_separator",      cfg.killSeparator);
        cfg.joinLogMarker     = r.getString("log_patterns", "join_log_marker",     cfg.joinLogMarker);
        cfg.joinText          = r.getString("log_patterns", "join_text",           cfg.joinText);
        cfg.leaveText         = r.getString("log_patterns", "leave_text",          cfg.leaveText);
        cfg.notSafeloggedText = r.getString("log_patterns", "not_safelogged_text", cfg.notSafeloggedText);
    }

    // [features] — core-tier root toggles. See mod_features.h.
    {
        cfg.featurePresenceTracking = r.getBool("features", "presence_tracking", true);
        cfg.featureChatHook         = r.getBool("features", "chat_hook",         true);
        cfg.featureTcpServer        = r.getBool("features", "tcp_server",        true);
    }
}

// ── Load offsets.ini ───────────────────────────────────────────────────────

static void loadOffsetsIni(const std::wstring& iniPath, modOffsets& off)
{
    ini::IniReader r;
    if (!r.load(iniPath)) {
        LOG_WARN("offsets.ini not found — using hardcoded defaults: %ls", iniPath.c_str());
        return;
    }
    LOG_DIAG("Loaded offsets.ini from %ls", iniPath.c_str());

    // [build]
    off.pe_timestamp = (uint32_t)r.getInt("build", "pe_timestamp", 0xB4CFB087u);

    // [rva]
    off.rva_GObjects       = (uintptr_t)r.getInt("rva", "GObjects", 0xA696330u);
    off.rva_FNameToString  = (uintptr_t)r.getInt("rva", "FNameToString", 0x137FE00u);
    // Confirmed via UE4SS log (MainExe @ 0x7ff61fef0000, ProcessEvent @
    // 0x7ff6214a2690) — this build/engine fork's vtable layout does not match
    // stock UE5.6, so ProcessEvent is hooked by fixed RVA, not vtable slot.
    // This RVA is also used as a manual call target by
    // ReadFTextAsString() in mod_chat_hook.cpp (calling the real
    // ProcessEvent ourselves, on the game thread, to invoke
    // Conv_TextToString) — see mod_chat_hook.h for the full rationale.
    off.rva_ProcessEvent   = (uintptr_t)r.getInt("rva", "ProcessEvent", 0x15B2690u);

    // [AController]
    off.ctrl_PlayerState     = (uint32_t)r.getInt("AController", "PlayerState",     0x2B8);
    off.ctrl_Pawn            = (uint32_t)r.getInt("AController", "Pawn",            0x2F0);
    off.ctrl_ControlRotPitch = (uint32_t)r.getInt("AController", "ControlRotPitch", 0x328);
    off.ctrl_ControlRotYaw   = (uint32_t)r.getInt("AController", "ControlRotYaw",   0x330);
    off.ctrl_ControlRotRoll  = (uint32_t)r.getInt("AController", "ControlRotRoll",  0x338);

    // [ATIPlayerController]
    // NOTE: TargetViewRotation offsets removed — position poll reads
    // AController::ControlRotation instead (ctrl_ControlRotPitch/Yaw below).
    off.ti_CheatManager         = (uint32_t)r.getInt("ATIPlayerController", "CheatManager",        0x418);
    off.ti_NetConnection        = (uint32_t)r.getInt("ATIPlayerController", "NetConnection",       0x528);
    off.ti_SteamId              = (uint32_t)r.getInt("ATIPlayerController", "SteamId",             0x780);
    off.ti_bIsAdminCred         = (uint32_t)r.getInt("ATIPlayerController", "bIsAdminCred",        0x7C0);
    off.ti_bIsDevCred           = (uint32_t)r.getInt("ATIPlayerController", "bIsDevCred",          0x7C1);
    off.ti_bIsSpectating        = (uint32_t)r.getInt("ATIPlayerController", "bIsSpectating",       0x9FA);
    off.ti_bPreparingToEntumb   = (uint32_t)r.getInt("ATIPlayerController", "bPreparingToEntumb",  0xBD1);
      
    // [APlayerState]
    off.ps_UniqueId         = (uint32_t)r.getInt("APlayerState", "UniqueId",       0x2C0);
    off.ps_PawnPrivate      = (uint32_t)r.getInt("APlayerState", "PawnPrivate",    0x328);
    off.ps_PlayerNameData   = (uint32_t)r.getInt("APlayerState", "PlayerNameData", 0x348);
    off.ps_PlayerNameNum    = (uint32_t)r.getInt("APlayerState", "PlayerNameNum",  0x350);

    // [AActor]
    off.actor_RootComponent = (uint32_t)r.getInt("AActor", "RootComponent", 0x1C0);

    // [USceneComponent]
    off.sc_TranslationX = (uint32_t)r.getInt("USceneComponent", "TranslationX", 0x148);
    off.sc_TranslationY = (uint32_t)r.getInt("USceneComponent", "TranslationY", 0x150);
    off.sc_TranslationZ = (uint32_t)r.getInt("USceneComponent", "TranslationZ", 0x158);

    // [UNetConnection]
    off.netconn_RemoteAddr = (uint32_t)r.getInt("UNetConnection", "RemoteAddr", 0xA8);

    // [ATICharacterBase]
    off.char_SteamId        = (uint32_t)r.getInt("ATICharacterBase", "SteamId",         0xAA8);
    off.char_bIsDead        = (uint32_t)r.getInt("ATICharacterBase", "bIsDead",         0x1958);
    off.char_bIsAIControlled= (uint32_t)r.getInt("ATICharacterBase", "bIsAIControlled", 0x1AA8);
    off.char_PlayerName     = (uint32_t)r.getInt("ATICharacterBase", "PlayerName",      0x1AE8);
    off.char_GroupId        = (uint32_t)r.getInt("ATICharacterBase", "GroupId",         0x1B10);
    off.char_FoodType = (uint32_t)r.getInt("ATICharacterBase", "FoodType", 0x1A20);
    off.char_ID       = (uint32_t)r.getInt("ATICharacterBase", "ID", 0x8A4);
    // Confirmed from a real UE4SS_ObjectDump.txt —
    // TICharacterBase:CustomizerData @ 0x1470 (struct CustomizerDataBase,
    // matching off::cust::* exactly — see mod_config.h's own comment on
    // this field). Default here is now the real, confirmed value; an
    // operator with a DIFFERENT game build/version can still override via
    // companion.ini same as any other offset if this ever drifts.
    off.char_CustomizerData = (uint32_t)r.getInt("ATICharacterBase", "CustomizerData",  0x1470);

    // [ATIDinosaurBase]
    off.dino_Growth = (uint32_t)r.getInt("ATIDinosaurBase", "Growth", 0x1E68);
    off.dino_PlayerMigrationZone = (uint32_t)r.getInt("ATIDinosaurBase", "PlayerMigrationZone", 0x2508);

    off.dino_CamCurve_Horizontal = (uint32_t)r.getInt("ATIDinosaurBase", "HorizontalCameraYawOffset", 0x1D28);
    off.dino_CamCurve_Downwards = (uint32_t)r.getInt("ATIDinosaurBase", "DownwardsCameraYawOffset", 0x1D30);
    off.dino_CamCurve_Upwards = (uint32_t)r.getInt("ATIDinosaurBase", "UpwardsCameraYawOffset", 0x1D38);
    off.dino_CamCurve_Up45 = (uint32_t)r.getInt("ATIDinosaurBase", "Up45CameraYawOffset", 0x1D40);
    off.dino_CamCurve_HorizontalZoomed = (uint32_t)r.getInt("ATIDinosaurBase", "HorizontalCameraYawOffsetZoomed", 0x1D48);
    off.dino_CamCurve_UpwardsZoomed = (uint32_t)r.getInt("ATIDinosaurBase", "DownwardsCameraYawOffsetZoomed", 0x1D50);
    off.dino_CamCurve_DownwardsZoomed = (uint32_t)r.getInt("ATIDinosaurBase", "UpwardsCameraYawOffsetZoomed", 0x1D58);
    off.dino_CamCurve_Up45Zoomed = (uint32_t)r.getInt("ATIDinosaurBase", "Up45CameraYawOffsetZoomed", 0x1D60);


    // [UObject] — universal offset, but kept configurable/re-derivable like
    // everything else in this file in case a future engine build ever moves it.
    off.obj_ClassPrivate = (uint32_t)r.getInt("UObject", "ClassPrivate", 0x10);

    // [TIGameModeBase]
    off.gm_AllPlayerControllers = (uint32_t)r.getInt("TIGameModeBase", "AllPlayerControllers", 0x370);

    LOG_DIAG("Offsets loaded: pe=0x%08X GObjects=0x%llX",
             off.pe_timestamp,
             (unsigned long long)off.rva_GObjects);
}

// ── Public API ──────────────────────────────────────────────────────────────────

bool loadConfig(const std::wstring& dllDir, InjConfig& cfg)
{
    cfg.dllDir      = dllDir;
    cfg.paDir       = dllDir + L"\\" + ISLE_ETUM_FOLDER;
    cfg.dataDir     = cfg.paDir + L"\\data";           // new data\ reorg
    cfg.playersDir  = cfg.dataDir + L"\\players";      // moved under data\ (was TheIsleETUM\players)
    cfg.miscDir     = cfg.dataDir + L"\\misc";         // new — holds linksPath below; CompanionConfig::miscDir (mod_companion_config.cpp) is the SAME physical folder, created again there too (belt-and-suspenders, same reasoning as dataDir)
    cfg.logPath     = cfg.paDir + L"\\TheIsleETUM.log";
    cfg.linksPath   = cfg.miscDir + L"\\mumble_links.json";   // moved under data\misc\ (was TheIsleETUM\mumble_links.json)

    // Ensure TheIsleETUM\ and TheIsleETUM\data\ exist before playersDir/
    // miscDir (or anything else under data\) is created — CreateDirectoryW
    // does not create missing parent directories, and this runs before
    // loadCompanionConfig (mod_main.cpp), so this is the first point
    // data\ needs to exist. All idempotent.
    CreateDirectoryW(cfg.paDir.c_str(),     nullptr);
    CreateDirectoryW(cfg.dataDir.c_str(),   nullptr);
    CreateDirectoryW(cfg.playersDir.c_str(), nullptr);
    CreateDirectoryW(cfg.miscDir.c_str(),   nullptr);

    std::wstring ETUMIni = cfg.paDir + L"\\config.ini";
    std::wstring offsetsIni = cfg.paDir + L"\\offsets.ini";

    loadETUMIni  (ETUMIni,    cfg);
    loadOffsetsIni(offsetsIni, cfg.offsets);

    // Re-initialise logger with the level read from file.
    log::init(cfg.debugLevel, cfg.logPath.c_str());

    LOG_DIAG("IsleETUM %s ready — server='%ls' port=%d debugLevel=%d chatHook=%s",
              ISLE_ETUM_VERSION_STR,
              cfg.serverName.c_str(),
              cfg.tcpPort,
              cfg.debugLevel,
              cfg.chatHook.c_str());

    return true;
}

void reloadOffsets(InjConfig& cfg)
{
    std::wstring offsetsIni = cfg.paDir + L"\\offsets.ini";
    uint32_t prevPe = cfg.offsets.pe_timestamp;

    loadOffsetsIni(offsetsIni, cfg.offsets);

    LOG_DIAG("Offsets reloaded — pe_timestamp=0x%08X (was 0x%08X)",
              cfg.offsets.pe_timestamp, prevPe);
}

} // namespace ETUM
