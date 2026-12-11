#pragma once
// mod_config.h — IsleETUM mod configuration aggregate
//
// InjConfig holds every setting from config.ini AND offsets.ini.
//         Two sub-structs (modOffsets) keep the namespaces clean.
//         All fields have safe defaults so the mod starts correctly even
//         if config.ini is absent.
//
// Loaded once at startup by mod_config.cpp. offsets.ini is read again
//         only after the automatic update (mod_offset_updater.h) rewrites it.
//
// Added the Advanced_Boom camera mode's offsets: 8
//         UCurveFloat* camera-arm curve pointers on ATIDinosaurBase plus
//         USceneComponent::RelativeScale3D (used as the "age" input for
//         those curves). See camerapositionmath.h/.cpp for how these are
//         used — they are read-only pointer/scalar fields, never written.
//
// Thread safety: InjConfig is loaded before any threads start. After that it
// is read-only. For a hot-reload, the caller must briefly hold an exclusive
// lock before swapping the config struct.

#pragma once
#include <cstdint>
#include <string>

namespace ETUM {

// ── Offset sub-struct (from offsets.ini) ────────────────────────────────

struct modOffsets {
    // Confirmed build tag
    uint32_t pe_timestamp          = 0xB4CFB087u;

    // RVAs (add ImageBase to get runtime address)
    uintptr_t rva_GObjects         = 0xA7C68B0u;
    uintptr_t rva_FNameToString    = 0x1389A70u;

    // ProcessEvent — confirmed via UE4SS log (MainExe base 0x7ff61fef0000,
    // ProcessEvent @ 0x7ff6214a2690 → RVA 0x15B2690) on build 0xB4CFB087.
    // This engine fork's UObject/UEngine vtable layout does NOT match stock
    // UE5.6 — vtable slot 67 resolves to garbage on this build (verified: it
    // produced a non-executable address and MH_CreateHook failed with
    // MH_ERROR_NOT_EXECUTABLE). Hook this fixed RVA directly instead of
    // walking GEngine's vtable.
    //
    // NOTE: version.dll never hooks this address — it is used ONLY as a
    // manual call target (we call INTO the real ProcessEvent ourselves, via
    // ReadFTextAsString in mod_chat_hook.cpp, and via CallGetFloatValue in
    // camerapositionmath.cpp, to safely decode FText chat content / sample
    // camera curves on demand). See mod_chat_hook.h's Bug 4 notes and
    // camerapositionmath.h note.
    uintptr_t rva_ProcessEvent     = 0x15BC360u;


    // AController
    uint32_t ctrl_PlayerState      = 0x2B8;
    uint32_t ctrl_Pawn             = 0x2F0;
    uint32_t ctrl_ControlRotPitch  = 0x328;
    uint32_t ctrl_ControlRotYaw    = 0x330;
    uint32_t ctrl_ControlRotRoll   = 0x338;

    // NOTE: TargetViewRotation offsets (old camera-read path) removed —
    // the ETUM position poll reads AController::ControlRotation instead
    // (ctrl_ControlRotPitch/ctrl_ControlRotYaw below), which stays live
    // regardless of camera-RPC gating.
    uint32_t ti_CheatManager        = 0x418;
    uint32_t ti_NetConnection       = 0x528;
    uint32_t ti_SteamId             = 0x780;
    uint32_t ti_bIsAdminCred        = 0x7C0;
    uint32_t ti_bIsDevCred          = 0x7C1;
    uint32_t ti_bIsSpectating       = 0x9FA;
    uint32_t ti_bPreparingToEntumb  = 0xBD1;

    // APlayerState
    uint32_t ps_UniqueId            = 0x2C0;
    uint32_t ps_PawnPrivate         = 0x328;
    uint32_t ps_PlayerNameData      = 0x348;
    uint32_t ps_PlayerNameNum       = 0x350;

    // AActor
    uint32_t actor_RootComponent    = 0x1C0;

    // USceneComponent
    // USceneComponent::RelativeLocation, an FVector of three doubles.
    // The dump confirms the stride: RelativeLocation 0x148, RelativeRotation
    // 0x160, RelativeScale3D 0x178 — 0x18 apart, i.e. 3x8-byte doubles, so
    // X/Y/Z are 0x148/0x150/0x158 and NOT a 4-byte-float layout.
    // The previous defaults (0x118/0x110/0x120) were stale AND internally
    // inconsistent — Y sat at a LOWER address than X, which no FVector
    // layout produces. offsets.ini overrides these, so the wrong values
    // only bit an install running without one, but they were wrong.
    uint32_t sc_TranslationX        = 0x148;
    uint32_t sc_TranslationY        = 0x150;
    uint32_t sc_TranslationZ        = 0x158;

    // USceneComponent::RelativeScale3D — used
    // as the "age" (0..1) input to the camera-curve interpolation. All
    // three axes are always identical on a growing dino, so only the X
    // component is ever read (see camerapositionmath.cpp). Default taken
    // from the same live-dump source as mod_test_logging.h's
    // SC_RelativeScale3D constant (0x178) — NOT copied from that file,
    // just the same confirmed byte offset.
    uint32_t sc_RelativeScale3D     = 0x178;

    // UNetConnection
    uint32_t netconn_RemoteAddr     = 0xA8;

    // ATICharacterBase
    uint32_t char_SteamId           = 0xAA8;
    uint32_t char_bIsDead           = 0x1958;
    uint32_t char_bIsAIControlled   = 0x1AA8;
    uint32_t char_PlayerName        = 0x1AE8;
    uint32_t char_GroupId           = 0x1B10;
    // [Map zones] ETIFoodType of the player's own dino. Same enum the
    // zone's MigrationDinoTypes list holds, which is what makes
    // "is this migration for MY species" answerable at all.
    uint32_t char_FoodType          = 0x1A20;
    // ATICharacterBase::ID — see ETUMPlayerState::characterId.
    uint32_t char_ID                = 0x8A4;

    // ATICharacterBase's OWN live CustomizerData property (an
    // FCustomizerDataBase, same 0xC8-byte struct/field layout as
    // off::cust::* in mod_dino_restore.h — see that namespace for the
    // per-color-field sub-offsets, which are struct-relative and apply
    // here unchanged). Deliberately separate from off::CustomizedData
    // (0x50, PlayerData.CustomizedData — a DIFFERENT struct instance
    // reached via TISaveManager::GetCharacterData reflection, used for
    // capture/restore) and spawn::CustomizerData (mod_dino_apply.cpp,
    // relative to a synthetic AddSpawnRequest params buffer) — this one
    // is the actual property on a LIVE, already-spawned character actor,
    // for the Point Shop "apply a skin without a respawn" feature
    // (mod_dino_skins.h). Confirmed from a real UE4SS_ObjectDump.txt:
    // TICharacterBase:CustomizerData at [o: 1470], struct type
    // /Script/TheIsle.CustomizerDataBase — that struct's own field
    // offsets (bIsFemale@0x8, SkinVariation@0xC, PatternIndex@0x10,
    // ThemeIndex@0x14, the 10 colors @0x18..0xA8, SkinCode@0xB8) match
    // off::cust::* exactly, cross-confirming both this offset AND that
    // table came from the same real class layout.
    uint32_t char_CustomizerData     = 0x1470;

    // ATIDinosaurBase
    uint32_t dino_Growth            = 0x1E68;

    // ATIDinosaurBase::PlayerMigrationZone: the ATIEdibleSpawner the game
    // currently assigns to this dinosaur as its personal migration zone
    // (null when it has none).
    uint32_t dino_PlayerMigrationZone = 0x2508;

    // ATIDinosaurBase third-person camera arm
    // curve pointers (UCurveFloat*, one asset reference each). Confirmed
    // offsets sourced the same way as dino_Growth above — a live object
    // dump — not copied from mod_test_logging.h's code, just the same
    // confirmed byte offsets. Reading these is a plain pointer read; the
    // actual curve VALUES are only obtained by calling
    // UCurveFloat::GetFloatValue() on whatever object each of these points
    // to (see camerapositionmath.cpp) — never assumed from a table.
    uint32_t dino_CamCurve_Horizontal        = 0x1D28;
    uint32_t dino_CamCurve_Downwards         = 0x1D30;
    uint32_t dino_CamCurve_Upwards           = 0x1D38;
    uint32_t dino_CamCurve_Up45              = 0x1D40;
    uint32_t dino_CamCurve_HorizontalZoomed  = 0x1D48;
    uint32_t dino_CamCurve_DownwardsZoomed   = 0x1D50;
    uint32_t dino_CamCurve_UpwardsZoomed     = 0x1D58;
    uint32_t dino_CamCurve_Up45Zoomed        = 0x1D60;

    // Universal UObject field — same on every UObject including
    // pawns and UClass instances. Used to compare a possessed pawn's own
    // class pointer against ScanResults::adminPawnClassObj to detect
    // BP_AdminPawn_C (admin free-cam) vs. a normal dinosaur pawn. Also
    // reused by camerapositionmath.cpp to resolve a pawn's class NAME
    // (persistence/logging context only — never for curve selection).
    uint32_t obj_ClassPrivate        = 0x10;

    // TIGameModeBase
    uint32_t gm_AllPlayerControllers = 0x370;
};

// ── Main config struct (from config.ini) ───────────────────────────────────────

struct InjConfig {
    // ── [server] ─────────────────────────────────────────────────────────────
    std::wstring serverName          = L"My Evrima Server";
    std::string  serverId            = "isle_evrima_main"; // used in Mumble context string
    int          gamePort            = 7778;
    std::string  serverExternalIp    = "203.0.113.42";     // for loopback substitution

    // ── [tcp] ─────────────────────────────────────────────────────────────────
    int          tcpPort             = 27020;
    std::string  tcpBindAddress      = "0.0.0.0";
    int          tcpMaxConnections   = 600;
    int          tcpConnectionTimeout= 30;    // seconds

    // Idle-session sweep cadence. Previously hardcoded as a
    // bare `std::this_thread::sleep_for(std::chrono::seconds(10))` inside
    // TcpServer::sweepThread() with no config key at all — found during the
    // full config-externalization audit alongside the two gaps already
    // noted elsewhere (presenceTtlSec/evictStale, chat dedup window).
    int          tcpSweepIntervalSec = 10;

    // Gates TcpServer's IsLocalNetworkAddress/NormalizeTestIp
    // same-host/same-LAN IP substitution (mod_tcp_server.cpp), which the
    // code's own header comment already flags as "TEST-ONLY... Gate/remove
    // this before going live" but which was previously unconditionally
    // active with no way to turn it off short of a recompile. Defaults to
    // true to preserve existing behavior on upgrade; set to false for a
    // production deployment where two real players might legitimately share
    // a LAN/NAT and should NOT be collapsed to the same identity.
    bool         tcpNormalizeLocalTestIps = true;

    // ── [proximity] ──────────────────────────────────────────────────────────
    float        paMinDist           = 5.0f;
    float        paMaxDist           = 500.0f;
    float        paBloom             = 0.5f;

    // ── [audio] ──────────────────────────────────────────────────────────────
// ── [audio] camera/listener mode ─────────────────────────────────────────
// Three modes now:
//
//   "basic"         (V1) — listener position = pawn position, no offset.
//   "boom"          (V2) — listener position = pawn position, offset
//                   backward along the live forward vector by a FIXED
//                   distance (boom_distance) plus a fixed vertical lift
//                   (camera_boom_height_offset). Does not track zoom or
//                   growth.
//   "advanced_boom" (V3) — same rotation math as "boom", but the boom
//                   DISTANCE is derived live from each dino's own camera
//                   curve assets (growth-aware, pitch-aware). See
//                   camerapositionmath.h for the full design. Zoom level
//                   is not yet trackable live, so this mode assumes the
//                   default (most-zoomed-out) zoom step until a live zoom
//                   signal is wired in.
    std::string  cameraMode = "boom";
    float        fixedBoomDistance = 300.0f;  // UU, "boom" mode only
    float        cameraBoomHeightOffset = 80.0f;   // UU, "boom" and "advanced_boom" modes


    // ── [channels] ───────────────────────────────────────────────────────────
    bool         routingEnabled      = true;
    std::string  aliveChannel        = "EVRIMA Alive";
    std::string  deadChannel         = "EVRIMA Dead";
    std::string  globalChannel       = "EVRIMA Global";
    std::string  groupChannelPrefix  = "EVRIMA Group-";
    float        routingIntervalSec  = 2.0f;

    // Channel passwords delivered to the plugin via GETCONFIG.
    // Empty string = no password for that channel. channelPassword is the
    // shared fallback applied to any managed channel without its own
    // override below. NEVER log any of these, at any debug level.
    std::string  channelPassword        = {};
    std::string  aliveChannelPassword   = {};
    std::string  deadChannelPassword    = {};
    std::string  globalChannelPassword  = {};
    std::string  groupChannelPassword   = {};

    // ── [presence] ───────────────────────────────────────────────────────────
    int          presenceTtlSec      = 180;
    int          refreshIntervalSec  = 15;
    int          positionPollMs      = 50;
    int          ipLinkTimeoutSec    = 60;

    // ── [chat] ───────────────────────────────────────────────────────────────
    // Default flipped from "updatechat" to "getchatmessage" —
    // GetChatMessage is the confirmed-safe, confirmed-working hook (no known
    // crash history; UpdateChat is documented as experimental/higher-risk,
    // and mod_chat_hook.h). GetChatMessage now also
    // decodes actual message content (see mod_chat_hook.cpp Bug 4 fix), so
    // there is no functional reason left to prefer UpdateChat by default.
    // "updatechat" remains a valid opt-in value for anyone who wants it.
    std::string  chatHook            = "getchatmessage";
    bool         chatLog             = true;

    // Previously a compile-time `kDedupWindowMs = 400ULL`
    // constexpr in mod_chat_hook.cpp with no config key at all. See
    // DedupCache::check_and_add()/cleanup() in mod_chat_hook.cpp.
    int          chatDedupWindowMs           = 400;   // ms
    int          chatDedupCleanupIntervalSec = 60;    // seconds

    // ── [data] ───────────────────────────────────────────────────────────────
    bool         playerDataEnabled   = true;
    // Whether MySQL storage is on lives ONLY in feature_toggle.ini
    // (FeatureId::MySQLMirroring / "mysql_mirroring") per the project's
    // standing "toggles live purely in feature_toggle.ini" rule —
    // mysqlEnabled, sessionsMysql, playerDataMysql and positionStreamMysql
    // all removed (see deploy/config.ini's [data] section for
    // the longer note). Connection settings below are NOT toggles, so
    // they stay here, same as every other migrated feature's own config
    // values (rcon's settings, voip's settings, etc.) already do.
    std::string  mysqlHost           = "localhost";
    int          mysqlPort           = 3306;
    std::string  mysqlUser           = "ETUM";
    std::string  mysqlPassword       = {};     // NEVER log this
    std::string  mysqlDatabase       = "isle_ETUM";

    // "blob" (default) =
    // player_dino_snapshots.snapshot_json, one JSON column per capture,
    // same shape the file version has always used. "wide" =
    // player_dino_snapshot_fields, one ROW PER CAPTURE with 173 real
    // named columns (one per field) — direct plain-SQL field access/edit
    // for every individual stat, without JSON functions; the project's own
    // explicit choice, see schema.sql's own comment on that table for the
    // full reasoning (an earlier version of "wide" was one row per FIELD
    // instead — a misunderstanding, corrected before it went anywhere
    // beyond one table and a small live test). Mirrors how the VOIP
    // backend and chatHook are each a single config value picking between
    // implementations, not separate schema files — a manual import that
    // applies the "wrong" table for this setting just leaves it unused/
    // empty; only the chosen one is ever read from or written to.
    // Unrecognized value falls back to "blob".
    std::string  snapshotStorageMode = "blob";

    // ── [rcon] ───────────────────────────────────────────────────────────────
    bool         rconEnabled         = false;
    std::string  rconHost            = "127.0.0.1";
    int          rconPort            = 8888;
    std::string  rconPassword        = {};

    // RCON timeouts. Externalized because they are the one
    // group here that depends on the OPERATOR'S network rather than on this
    // code: the defaults assume RCON on localhost, and a remote or
    // high-latency RCON legitimately needs more time. Hardcoding them meant
    // "RCON doesn't work on my setup" had no fix short of a rebuild.
    int          rconConnectTimeoutMs    = 1500;
    int          rconAuthTimeoutMs       = 500;
    int          rconPerRecvTimeoutMs    = 400;   // each individual recv()'s SO_RCVTIMEO
    int          rconOverallRecvBudgetMs = 2000;  // total time RecvResponse keeps trying
    int          rconSyncIntervalSec = 60;

    // ── [mumble] ──────────────────────────────────────────────────────────────
    // Ice connection config. This runs IN-PROCESS inside version.dll (NOT a
    // separate process/binary — see mod_ice_client.h). Covers: host-discovery
    // publish, per-character obfuscation, the two-stage cipher, and
    // group-channel creation. The Ice wire protocol is implemented directly
    // in mod_ice_client.cpp; no Ice SDK is needed.
    std::string  iceHost                       = {};      // blank = auto-discover (see mod_ice_client.h)
    int          icePort                      = 6502;    // Murmur's default Ice port
    std::string  iceSecret                    = {};       // matches Murmur's icesecretread/icesecretwrite; NEVER log
    bool         iceAutoConnect               = true;     // blank iceHost + this false = never attempt Ice at all

    bool         iceObfuscateDescription       = true;    // [isle-ETUM] delimiter wrap (no longer per-char color spans — see shared_obfuscation.h)
    int          iceObfuscationRecheckIntervalSec = 300;  // self-heal cadence

    bool         icePayloadCipherEnabled       = true;    // two-stage cipher
    std::string  icePayloadCipherKey           = "ChangeMe123"; // admin Key; NEVER log

    // ── [logging] ─────────────────────────────────────────────────────────────
    int          debugLevel          = 1;   // 0=OFF (no file), 1=BASIC…5=EXCESSIVE

    // ── [offsets] ─────────────────────────────────────────────────────────────
    // On a PE timestamp mismatch, refresh offsets.ini from UE4SS.log and
    // UE4SS_ObjectDump.txt (see mod_offset_updater.h).
    bool         autoUpdateOffsets   = true;

    // ── [startup] ─────────────────────────────────────────────────────────────
    // The wait for the server to finish loading the map before the mod installs its hooks.
    uint32_t     readyTimeoutMs             = 300000;   // give up waiting and carry on after this long
    uint32_t     readyPollMs                = 1000;     // how often the server log is checked
    uint32_t     readyHeartbeatMs           = 10000;    // how often progress is logged while waiting
    uint32_t     readyFileMissingFallbackMs = 30000;    // fixed wait if the server log never appears

    // ── [threading] ───────────────────────────────────────────────────────────
    // Most jobs that may be queued for the game thread at once; the oldest is dropped beyond this.
    uint32_t     gameThreadMaxQueued = 256;

    // ── [log_patterns] ────────────────────────────────────────────────────────
    // Text the mod looks for in the game's own log. They are settings so a wording
    // change in a game update can be fixed in config.ini without a new mod build.
    std::string  readyMarker       = "LogGlobalStatus: UEngine::LoadMap Load map complete";
    std::string  killLogMarker     = "LogTheIsleKillData";
    std::string  killSeparator     = "- Killed the following player:";
    std::string  joinLogMarker     = "LogTheIsleJoinData";
    std::string  joinText          = "Joined The Server";
    std::string  leaveText         = "Left The Server";
    std::string  notSafeloggedText = "while not being safelogged";

    // ── [features] ────────────────────────────────────────────────────────────
    // Core-tier root toggles. See mod_features.h for the full
    // architecture — these three are the roots; every other feature
    // (routing, MySQL storage, RCON) is a dependent that gets forced off (with
    // a logged reason) if the root(s) it needs aren't enabled. All three
    // default to true to preserve existing behavior — this section exists
    // so an operator/tester can cleanly disable one root (e.g. to run a
    // TCP-only smoke test with chat/presence hooks uninstalled) without
    // recompiling.
    bool         featurePresenceTracking = true;
    bool         featureChatHook         = true;
    bool         featureTcpServer        = true;

    // ── Offsets (from offsets.ini) ──────────────────────────────────────
    modOffsets   offsets;

    // ── Derived paths (set after load based on DLL directory) ────────────────
    std::wstring dllDir;          // Win64\ (no trailing slash)
    std::wstring paDir;           // Win64\TheIsleETUM
    std::wstring dataDir;         // Win64\TheIsleETUM\data — new data\ reorg; must exist before playersDir/miscDir below are created (CreateDirectoryW does not create missing parents)
    std::wstring playersDir;      // Win64\TheIsleETUM\data\players — moved under data\ (was Win64\TheIsleETUM\players) — mirrors CompanionConfig::playersDir, same physical folder
    std::wstring miscDir;         // Win64\TheIsleETUM\data\misc — new — holds linksPath below; mirrors CompanionConfig::miscDir, same physical folder
    std::wstring logPath;         // Win64\TheIsleETUM\TheIsleETUM.log — stays at the root, not part of the data\ reorg
    std::wstring linksPath;       // Win64\TheIsleETUM\data\misc\mumble_links.json — moved under data\misc\ (was Win64\TheIsleETUM\mumble_links.json)
};

// ── Loader ───────────────────────────────────────────────────────────────────

// Populate `cfg` from config.ini and offsets.ini relative to `dllDir`.
// Returns true even if files are absent (defaults are safe).
// Logs warnings via LOG_WARN — logger must be pre-initialised with at least level 1.
bool loadConfig(const std::wstring& dllDir, InjConfig& cfg);

// Reload only the offsets file (called after the automatic update rewrites it).
// Does NOT reload config.ini — that requires a full restart.
void reloadOffsets(InjConfig& cfg);

} // namespace ETUM
