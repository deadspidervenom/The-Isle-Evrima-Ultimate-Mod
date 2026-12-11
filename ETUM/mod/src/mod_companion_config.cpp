// ============================================================
// PURPOSE: companion.ini loader implementation. See mod_companion_config.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include "mod_companion_config.h"

#include <cctype>   // isspace — heatmap_thresholds parser
#include <cmath>    // std::isfinite / std::fabs - multi-point map calibration validation
#include <cstdio>    // sscanf_s - the calibration readings list
#include <string>   // std::stoi
#include <vector>
#include "mod_ini_reader.h"
#include "mod_logger.h"
#include "mod_skin_animation.h"   // kMinAnimColors etc. are set from companion.ini below
#include "mod_skin_images.h"      // skinimg::kMaxImageBytes

namespace ETUM::companion {

CompanionConfig g_companionCfg;

bool loadCompanionConfig(const std::wstring& dllDir, const std::wstring& paDir, CompanionConfig& cfg)
{
    cfg.companionIniPath             = paDir + L"\\companion.ini";   // stays at the root — not part of the data\ reorg

    // TheIsleETUM\data\ must exist before ANY
    // subfolder under it is created — CreateDirectoryW does not create
    // missing parents. mod_config.cpp's loadConfig() also creates this
    // (it runs first, before loadCompanionConfig — see mod_main.cpp),
    // creating it again here too is belt-and-suspenders in case init
    // order ever changes, same reasoning as AffiliateRegistry::LoadOrSeed
    // re-creating affiliatesDir below.
    cfg.dataDir                      = paDir + L"\\data";
    CreateDirectoryW(cfg.dataDir.c_str(), nullptr);

    // Moved up here (used to be set just before
    // partyCodesFile/mapCalibrationFile, further down) because bansPath
    // below now lives under it too — needs to exist before anything
    // resolves a path through it, not just its original two users.
    cfg.miscDir = cfg.dataDir + L"\\misc";
    CreateDirectoryW(cfg.miscDir.c_str(), nullptr);

    cfg.reportsDir                   = cfg.dataDir + L"\\reports";   // moved under data\ — was TheIsleETUM\reports
    cfg.suspiciousActivityLogPath    = cfg.reportsDir + L"\\suspicious_activity.log";
    cfg.playersDir                   = cfg.dataDir + L"\\players";   // moved under data\ — was TheIsleETUM\players — kept in sync with InjConfig::playersDir (mod_config.cpp), same physical folder
    cfg.bansPath                     = cfg.miscDir + L"\\bans.ndjson";   // moved under data\misc\ — was TheIsleETUM\bans.ndjson

    // Ensure the reports\ folder exists up front — same idempotent
    // CreateDirectoryW convention used everywhere else in this project
    // (mod_config.cpp's paDir/playersDir creation, mod_player_store.cpp's
    // ensurePlayerDir). Per-IP subfolders are created lazily on first
    // write (see AppendPersonalSuspiciousLog in mod_companion_credentials.cpp).
    CreateDirectoryW(cfg.reportsDir.c_str(), nullptr);

    ini::IniReader r;
    bool loaded = r.load(cfg.companionIniPath);
    if (!loaded) {
        LOG_WARN("companion.ini not found — using all defaults: %ls", cfg.companionIniPath.c_str());
        // Fall through: cfg keeps its struct defaults. gameIniFullPath still
        // needs resolving below regardless of whether the file loaded.
    }
    else {
        LOG_DIAG("Loaded companion.ini from %ls", cfg.companionIniPath.c_str());
    }

    cfg.enabled              = r.getBool  ("companion", "enabled",               cfg.enabled);
    cfg.bindAddress          = r.getString("companion", "bind_address",         cfg.bindAddress);
    cfg.port                 = (int)r.getInt("companion", "port",                cfg.port);
    cfg.maxConnections       = (int)r.getInt("companion", "max_connections",     cfg.maxConnections);
    cfg.connectionTimeoutSec = (int)r.getInt("companion", "connection_timeout_sec", cfg.connectionTimeoutSec);
    cfg.maxLineBytes         = (int)r.getInt("companion", "max_line_bytes",      cfg.maxLineBytes);

    // [New] Server-operator decision, never the companion app's — see
    // header comment. Default true (matches this project's existing VOIP
    // subsystem being on by default).
    cfg.voipEnabled          = r.getBool("companion", "voip_enabled",           cfg.voipEnabled);

    cfg.gameIniRelativePath  = r.getString("admin", "game_ini_relative_path",    cfg.gameIniRelativePath);
    cfg.adminListReloadSec   = (int)r.getInt("admin", "admin_list_reload_sec",   cfg.adminListReloadSec);

    // See mod_companion_config.h's
    // own comments on these fields for what "active" vs "dead" capping
    // actually means (per-folder vs shared-across-all-folders).
    cfg.dinoActiveSnapshotCapCount = (uint32_t)r.getInt("dino_restore", "active_snapshot_cap_count", cfg.dinoActiveSnapshotCapCount);
    cfg.dinoActiveSnapshotCapBytes = (uint64_t)r.getInt("dino_restore", "active_snapshot_cap_bytes", (int64_t)cfg.dinoActiveSnapshotCapBytes);
    cfg.dinoDeadSnapshotCapCount   = (uint32_t)r.getInt("dino_restore", "dead_snapshot_cap_count",   cfg.dinoDeadSnapshotCapCount);
    cfg.dinoDeadSnapshotCapBytes   = (uint64_t)r.getInt("dino_restore", "dead_snapshot_cap_bytes",   (int64_t)cfg.dinoDeadSnapshotCapBytes);
    cfg.dinoLiveUpdateIntervalMs   = (uint32_t)r.getInt("dino_restore", "live_update_interval_ms",   cfg.dinoLiveUpdateIntervalMs);

    // [Dino Storage — NEW] See mod_companion_config.h's own comment on
    // these three fields for the project's specified numbers/rationale.
    cfg.dinoStorageDefaultSlots  = (uint32_t)r.getInt("dino_storage", "default_slots",    cfg.dinoStorageDefaultSlots);
    cfg.dinoStorageMaxSlots      = (uint32_t)r.getInt("dino_storage", "max_slots",        cfg.dinoStorageMaxSlots);
    cfg.dinoStoragePointsPerSlot = r.getInt("dino_storage", "points_per_slot", cfg.dinoStoragePointsPerSlot);

    // See mod_companion_config.h's own
    // comment on these fields.
    cfg.customSkinsEnabled         = r.getBool("skins", "custom_skins_enabled",         cfg.customSkinsEnabled);
    cfg.customSkinSlotCount        = (uint32_t)r.getInt("skins", "custom_skin_slot_count", cfg.customSkinSlotCount);
    cfg.customSkinMaxSlots         = (uint32_t)r.getInt("skins", "custom_skin_max_slots",  cfg.customSkinMaxSlots);
    cfg.customSkinUnlockPointsCost = r.getInt("skins",  "custom_skin_unlock_points_cost", cfg.customSkinUnlockPointsCost);
    cfg.customSkinExtraSlotPointsCost = r.getInt("skins", "custom_skin_extra_slot_points_cost", cfg.customSkinExtraSlotPointsCost);
    cfg.defaultPresetPointsCost    = r.getInt("skins",  "default_preset_points_cost",   cfg.defaultPresetPointsCost);

    // See the header comment on these fields.
    cfg.animatedSkinsUnlockPointsCost = r.getInt("skins", "animated_skins_unlock_points_cost", cfg.animatedSkinsUnlockPointsCost);
    cfg.skinAnimationIntervalMs       = (uint32_t)std::min<int64_t>(std::max<int64_t>(r.getInt("skins", "skin_animation_interval_ms", cfg.skinAnimationIntervalMs), 30), 5000);
    cfg.skinAnimationMaxActive        = (uint32_t)std::max<int64_t>(r.getInt("skins", "skin_animation_max_active", cfg.skinAnimationMaxActive), 0);
    cfg.skinAnimationNeedOtherPlayers = r.getBool("skins", "skin_animation_need_other_players", cfg.skinAnimationNeedOtherPlayers);
    cfg.animatedSkinMaxColors         = (uint32_t)std::min<int64_t>(std::max<int64_t>(r.getInt("skins", "animated_skin_max_colors", cfg.animatedSkinMaxColors), 2), 32);

    cfg.presetProtectionEnabled    = r.getBool("skins", "preset_protection_enabled",    cfg.presetProtectionEnabled);
    cfg.affiliateProtectionEnabled = r.getBool("skins", "affiliate_protection_enabled", cfg.affiliateProtectionEnabled);
    cfg.protectionColorTolerance   = r.getFloat("skins", "protection_color_tolerance",  cfg.protectionColorTolerance);

    // See mod_companion_config.h's own comments on these five
    // for why the window is measured against death DETECTION rather than
    // death, and why the log trims rather than truncates.
    // Operator-facing tunables — see the header for why these
    // specifically, and for what deliberately stays
    // compiled in.
    cfg.snapshotIntervalMs           = (uint32_t)r.getInt("dino_restore", "snapshot_interval_ms",   cfg.snapshotIntervalMs);
    cfg.snapshotRingCapacity         = (uint32_t)r.getInt("dino_restore", "snapshot_ring_capacity", cfg.snapshotRingCapacity);
    cfg.maxFavoriteDeadDinos         = (uint32_t)r.getInt("dino_restore", "max_favorite_dead_dinos", cfg.maxFavoriteDeadDinos);
    cfg.mapZoneRediscoverIntervalMs  = (uint32_t)r.getInt("map", "zone_rediscover_interval_ms",     cfg.mapZoneRediscoverIntervalMs);
    cfg.heatmapMaxTrailPoints        = (uint32_t)r.getInt("map", "heatmap_max_trail_points",        cfg.heatmapMaxTrailPoints);

    // Limits that used to be compiled in.
    cfg.killFeedMaxCacheEntries      = (uint32_t)std::max<int64_t>(r.getInt("killfeed", "max_cache_entries", cfg.killFeedMaxCacheEntries), 16);
    cfg.killFeedLiveVitalsTtlMs      = (uint32_t)std::max<int64_t>(r.getInt("killfeed", "live_vitals_ttl_ms", cfg.killFeedLiveVitalsTtlMs), 1000);
    cfg.mapZoneMaxSplinePoints       = (int32_t)std::max<int64_t>(r.getInt("map", "zone_max_spline_points", cfg.mapZoneMaxSplinePoints), 4);
    cfg.mapZoneMinRadius             = std::max(r.getFloat("map", "zone_min_radius", cfg.mapZoneMinRadius), 0.0);
    cfg.skinAnimationMinColors       = (uint32_t)std::max<int64_t>(r.getInt("skins", "animation_min_colors", cfg.skinAnimationMinColors), 2);
    cfg.skinAnimationAdminMaxColors  = (uint32_t)std::max<int64_t>(r.getInt("skins", "animation_admin_max_colors", cfg.skinAnimationAdminMaxColors), cfg.skinAnimationMinColors);
    cfg.skinAnimationMinDurationMs   = (uint32_t)std::max<int64_t>(r.getInt("skins", "animation_min_duration_ms", cfg.skinAnimationMinDurationMs), 1);
    cfg.skinAnimationMaxDurationMs   = (uint32_t)std::max<int64_t>(r.getInt("skins", "animation_max_duration_ms", cfg.skinAnimationMaxDurationMs), cfg.skinAnimationMinDurationMs);
    cfg.skinScreenshotMaxImageBytes  = (uint32_t)std::max<int64_t>(r.getInt("skins", "screenshot_max_image_bytes", cfg.skinScreenshotMaxImageBytes), 1024);
    cfg.dinoIdentityGrowthDropThreshold = r.getFloat("dino_storage", "identity_growth_drop_threshold", cfg.dinoIdentityGrowthDropThreshold);
    cfg.dinoStoredLoadGrowthThreshold   = r.getFloat("dino_storage", "stored_load_growth_threshold", cfg.dinoStoredLoadGrowthThreshold);

    // The skin limits live in headers that many files use; they are plain variables set here.
    ETUM::companion::kMinAnimColors     = cfg.skinAnimationMinColors;
    ETUM::companion::kAdminMaxColors    = cfg.skinAnimationAdminMaxColors;
    ETUM::companion::kMinDurationMs     = cfg.skinAnimationMinDurationMs;
    ETUM::companion::kMaxDurationMs     = cfg.skinAnimationMaxDurationMs;
    ETUM::companion::skinimg::kMaxImageBytes = cfg.skinScreenshotMaxImageBytes;

    cfg.killfeedEnabled              = r.getBool("killfeed", "enabled",                   cfg.killfeedEnabled);
    cfg.killfeedAttributionWindowMs  = (uint32_t)r.getInt("killfeed", "attribution_window_ms", cfg.killfeedAttributionWindowMs);
    cfg.killfeedCacheTtlMs           = (uint32_t)r.getInt("killfeed", "cache_ttl_ms",      cfg.killfeedCacheTtlMs);
    cfg.killfeedLogMaxBytes          = (uint64_t)r.getInt("killfeed", "log_max_bytes",     (int64_t)cfg.killfeedLogMaxBytes);
    cfg.killfeedQueryMaxRows         = (uint32_t)r.getInt("killfeed", "query_max_rows",    cfg.killfeedQueryMaxRows);
    cfg.killfeedInferEnvironmentalCause = r.getBool("killfeed", "infer_environmental_cause", cfg.killfeedInferEnvironmentalCause);
    cfg.killfeedDepletionThresholdPct   = (uint32_t)r.getInt("killfeed", "depletion_threshold_pct", cfg.killfeedDepletionThresholdPct);
    cfg.killfeedDepletionFloor          = (float)r.getFloat("killfeed", "depletion_floor", cfg.killfeedDepletionFloor);
    cfg.killfeedBloodCriticalPct        = (uint32_t)r.getInt("killfeed", "blood_critical_pct", cfg.killfeedBloodCriticalPct);

    // ip_match_enabled no longer read — see mod_companion_config.h's
    // own comment on the removed ipMatchEnabled field.
    cfg.allowLoopbackAlways  = r.getBool("anticheat", "allow_loopback_always",   cfg.allowLoopbackAlways);

    cfg.nonAdminMaxRequestsPerSec   = (int)r.getInt("ratelimit", "non_admin_max_requests_per_sec",   cfg.nonAdminMaxRequestsPerSec);
    cfg.nonAdminMaxInFlightRequests = (int)r.getInt("ratelimit", "non_admin_max_in_flight_requests", cfg.nonAdminMaxInFlightRequests);

    cfg.suspiciousPersonalLogRateLimitSec = (int)r.getInt("validation", "suspicious_personal_log_rate_limit_sec",
        cfg.suspiciousPersonalLogRateLimitSec);

    cfg.pointsPerPlaytimeInterval = (int)r.getInt("points", "points_per_playtime_interval", cfg.pointsPerPlaytimeInterval);
    cfg.playtimeIntervalMinutes   = (int)r.getInt("points", "playtime_interval_minutes",   cfg.playtimeIntervalMinutes);
    cfg.playtimeAccrualTickSec    = (int)r.getInt("points", "playtime_accrual_tick_sec",   cfg.playtimeAccrualTickSec);
    cfg.watchHeartbeatIntervalSec = (int)r.getInt("points", "watch_heartbeat_interval_sec", cfg.watchHeartbeatIntervalSec);
    cfg.watchMilestoneMinutes     = (int)r.getInt("points", "watch_milestone_minutes",     cfg.watchMilestoneMinutes);
    cfg.pointsPerWatchMilestone   = (int)r.getInt("points", "points_per_watch_milestone",  cfg.pointsPerWatchMilestone);

    // In-game event rewards — see this field's own
    // header comment in mod_companion_config.h.
    // event_rewards_enabled and points_per_mutation_unlock no longer
    // read — see mod_companion_config.h's own comment on the removed
    // eventRewardsEnabled/pointsPerMutationUnlock fields.
    cfg.growthMilestoneStep       = r.getFloat("points", "growth_milestone_step",      cfg.growthMilestoneStep);
    cfg.pointsPerGrowthMilestone  = (int)r.getInt("points", "points_per_growth_milestone", cfg.pointsPerGrowthMilestone);
    cfg.pointsForFullGrowth       = (int)r.getInt("points", "points_for_full_growth",      cfg.pointsForFullGrowth);
    cfg.pointsForPrimeAchieved    = (int)r.getInt("points", "points_for_prime_achieved",   cfg.pointsForPrimeAchieved);
    // Secret/quest mutation requirement unlock —
    // see this field's own header comment for why this replaced watching
    // slot1..4 directly.
    cfg.pointsPerMutationRequirementUnlock =
        (int)r.getInt("points", "points_per_mutation_requirement_unlock", cfg.pointsPerMutationRequirementUnlock);

    // Vitals/nutrient LOW warnings — notification
    // only, no points; see this field's own header comment for the
    // two-tier hysteresis design and why there's no per-vital max value
    // configured here (self-calibrated per-life peak instead).
    // vitals_warning_enabled no longer read — see
    // mod_companion_config.h's own comment on the removed
    // vitalsWarningEnabled field.
    cfg.vitalsWarningHighPct      = r.getFloat("points", "vitals_warning_high_pct", cfg.vitalsWarningHighPct);
    cfg.vitalsWarningLowPct       = r.getFloat("points", "vitals_warning_low_pct",  cfg.vitalsWarningLowPct);

    // prime_condition_notifications_enabled no longer
    // read — see mod_companion_config.h's own comment on the removed
    // primeConditionNotificationsEnabled field.

    // [New] Content Creator chat send — see header comment. Blank
    // (r's own default-string behavior) unless an operator has set them.
    cfg.twitchClientId     = r.getString("oauth", "twitch_client_id",     cfg.twitchClientId);
    cfg.twitchClientSecret = r.getString("oauth", "twitch_client_secret", cfg.twitchClientSecret);
    cfg.googleClientId     = r.getString("oauth", "google_client_id",     cfg.googleClientId);
    cfg.googleClientSecret = r.getString("oauth", "google_client_secret", cfg.googleClientSecret);
    cfg.youtubeApiKey      = r.getString("oauth", "youtube_api_key",      cfg.youtubeApiKey);

    // affiliates\ — same idempotent CreateDirectoryW convention as reports\
    // above (: AffiliateRegistry::LoadOrSeed also calls this again on
    // its own, harmlessly — belt-and-suspenders against init-order changes).
    cfg.affiliatesDir = cfg.dataDir + L"\\affiliates";   // moved under data\ — was TheIsleETUM\affiliates
    CreateDirectoryW(cfg.affiliatesDir.c_str(), nullptr);

    cfg.skinsDir = cfg.dataDir + L"\\skins";   // moved under data\ — was TheIsleETUM\skin_presets; SkinPresetRegistry::LoadOrSeed derives Presets\/Content_Creators\/Legacy\ from this itself
    CreateDirectoryW(cfg.skinsDir.c_str(), nullptr);

    // TheIsleETUM\data\misc\ — holds
    // party_codes.json and map_calibration.ini below (and
    // spawn_capture.json, written separately by mod_hooks.cpp; bans.ndjson
    // and mumble_links.json also live here now, set just below/in
    // mod_config.cpp's InjConfig respectively).
    // Already created near the top of this function (needed earlier by
    // bansPath) — nothing left to do here but resolve the two paths.
    cfg.partyCodesFile = cfg.miscDir + L"\\party_codes.json";   // moved under data\misc\ — was TheIsleETUM\party_codes.json
    cfg.mapShowAllPlayers = r.getBool("map", "show_all_players", cfg.mapShowAllPlayers);
    cfg.mapPartyModeEnabled = r.getBool("map", "party_mode_enabled", cfg.mapPartyModeEnabled);
    cfg.mapSpeciesModeEnabled = r.getBool("map", "species_mode_enabled", cfg.mapSpeciesModeEnabled);

    cfg.mapHeatmapEnabled      = r.getBool("map", "heatmap_enabled", cfg.mapHeatmapEnabled);
    cfg.mapHeatmapAdminOnly    = r.getBool("map", "heatmap_admin_only", cfg.mapHeatmapAdminOnly);
    cfg.mapHeatmapCellSize     = (double)r.getInt("map", "heatmap_cell_size", (int)cfg.mapHeatmapCellSize);
    cfg.mapHeatmapStampRadius  = (double)r.getInt("map", "heatmap_stamp_radius", (int)cfg.mapHeatmapStampRadius);
    {
        // Comma-separated, e.g. heatmap_thresholds=10,25,50,100,200.
        const std::string raw = r.getString("map", "heatmap_thresholds", "");
        if (!raw.empty()) {
            std::vector<int32_t> parsed;
            std::string cur;
            for (char c : raw + ",") {
                if (c == ',') {
                    if (!cur.empty()) { try { parsed.push_back((int32_t)std::stoi(cur)); } catch (...) {} cur.clear(); }
                } else if (!isspace((unsigned char)c)) cur.push_back(c);
            }
            if (!parsed.empty()) cfg.mapHeatmapThresholds = std::move(parsed);
        }
    }
    cfg.mapRefreshIntervalMs = (uint32_t)r.getInt("map", "refresh_interval_ms", (int)cfg.mapRefreshIntervalMs);
    // A zero/negative interval would spin the client's poll loop with no
    // delay at all, so floor it rather than trusting the ini.
    if (cfg.mapRefreshIntervalMs < 100) cfg.mapRefreshIntervalMs = 100;
    cfg.waypointsEnabled = r.getBool("map", "waypoints_enabled", cfg.waypointsEnabled);
    cfg.waypointsMaxPerPlayer = (uint32_t)r.getInt("map", "waypoints_max_per_player", (int)cfg.waypointsMaxPerPlayer);
    cfg.waypointsSharingAllowed = r.getBool("map", "waypoints_sharing_allowed", cfg.waypointsSharingAllowed);
    cfg.mapZonesEnabled = r.getBool("map", "zones_enabled", cfg.mapZonesEnabled);

    // Calibration comes from its OWN file, not companion.ini — see
    // CompanionConfig::mapCalMinX. Missing file simply leaves the
    // compiled defaults in place, which are a real working calibration
    // rather than placeholders, so a fresh install has a usable map.
    cfg.mapCalibrationFile = cfg.miscDir + L"\\map_calibration.ini";   // moved under data\misc\ — was TheIsleETUM\map_calibration.ini
    {
        ini::IniReader cal;
        cal.load(cfg.mapCalibrationFile); // missing file is fine — defaults stand
        cfg.mapCalMinX = cal.getFloat("bounds", "min_x", cfg.mapCalMinX);
        cfg.mapCalMaxX = cal.getFloat("bounds", "max_x", cfg.mapCalMaxX);
        cfg.mapCalMinY = cal.getFloat("bounds", "min_y", cfg.mapCalMinY);
        cfg.mapCalMaxY = cal.getFloat("bounds", "max_y", cfg.mapCalMaxY);
        cfg.mapCalRevision = (uint32_t)cal.getInt("bounds", "revision", (int)cfg.mapCalRevision);

        // [Multi-point] Affine + the readings it came from. Anything unusable is ignored (bounds-only), never served.
        if (cal.getBool("affine", "enabled", false)) {
            const double a = cal.getFloat("affine", "a", 0), b = cal.getFloat("affine", "b", 0), c0 = cal.getFloat("affine", "c", 0);
            const double d = cal.getFloat("affine", "d", 0), e = cal.getFloat("affine", "e", 0), f = cal.getFloat("affine", "f", 0);
            const double det = a * e - b * d;
            if (std::isfinite(a) && std::isfinite(b) && std::isfinite(c0) && std::isfinite(d) && std::isfinite(e) && std::isfinite(f) &&
                std::fabs(det) > 1e-15) {
                cfg.mapCalHasAffine = true;
                cfg.mapCalAffine[0] = a; cfg.mapCalAffine[1] = b; cfg.mapCalAffine[2] = c0;
                cfg.mapCalAffine[3] = d; cfg.mapCalAffine[4] = e; cfg.mapCalAffine[5] = f;
            } else {
                LOG_WARN("[MapCal] data\\misc\\map_calibration.ini has an unusable [affine] section - using the bounds only.");
            }
        }
        cfg.mapCalPoints.clear();
        {
            const int64_t n = cal.getInt("points", "count", 0);
            for (int64_t i = 0; i < n && i < 64; ++i) {
                const std::string v = cal.getString("points", ("p" + std::to_string(i)).c_str(), "");
                double wx, wy, px, py; int on = 1;
                if (sscanf_s(v.c_str(), "%lf,%lf,%lf,%lf,%d", &wx, &wy, &px, &py, &on) >= 4 &&
                    std::isfinite(wx) && std::isfinite(wy) && std::isfinite(px) && std::isfinite(py)) {
                    CompanionConfig::MapCalPoint p; p.wx = wx; p.wy = wy; p.px = px; p.py = py; p.on = (on != 0);
                    cfg.mapCalPoints.push_back(p);
                }
            }
        }

        // A zero span would make the client divide by zero and place every
        // marker at a non-finite pixel, which crashes its layout pass
        // rather than merely looking wrong. Reject rather than serve it.
        if (cfg.mapCalMaxX - cfg.mapCalMinX == 0.0 || cfg.mapCalMaxY - cfg.mapCalMinY == 0.0) {
            LOG_WARN("[MapCal] data\\misc\\map_calibration.ini has a zero-width span — ignoring it and using defaults.");
            cfg.mapCalMinX = -507860.8430878579; cfg.mapCalMaxX = 607729.1012276281;
            cfg.mapCalMinY = -608355.0558928575; cfg.mapCalMaxY = 507661.9965560145;
        }
    }
    cfg.mapPositionSource = r.getString("map", "position_source", cfg.mapPositionSource);

    // Resolve Game.ini path relative to the DLL directory (Win64\), same
    // convention as mod_main.cpp's DeriveServerLogPath() for TheIsle.log.
    cfg.gameIniFullPath = dllDir + L"\\" + std::wstring(cfg.gameIniRelativePath.begin(), cfg.gameIniRelativePath.end());

    if (cfg.maxLineBytes < 4096) {
        LOG_WARN("companion.ini [companion] max_line_bytes=%d is smaller than the Mumble "
            "protocol's own 4096-byte floor — clamping to 4096", cfg.maxLineBytes);
        cfg.maxLineBytes = 4096;
    }

    LOG_DIAG("CompanionConfig: enabled=%d bind=%s:%d maxConn=%d voipEnabled=%d gameIni='%ls' reports='%ls'",
        (int)cfg.enabled, cfg.bindAddress.c_str(), cfg.port, cfg.maxConnections,
        (int)cfg.voipEnabled, cfg.gameIniFullPath.c_str(), cfg.reportsDir.c_str());

    // Never logs the secrets themselves — only whether each provider looks
    // configured, so an operator can confirm companion.ini was picked up
    // correctly without the log file itself becoming something that leaks
    // the secret.
    LOG_DIAG("CompanionConfig: oauth twitchConfigured=%d googleConfigured=%d youtubeApiKeyConfigured=%d",
        (int)(!cfg.twitchClientId.empty() && !cfg.twitchClientSecret.empty()),
        (int)(!cfg.googleClientId.empty() && !cfg.googleClientSecret.empty()),
        (int)(!cfg.youtubeApiKey.empty()));

    return true;
}

} // namespace ETUM::companion
