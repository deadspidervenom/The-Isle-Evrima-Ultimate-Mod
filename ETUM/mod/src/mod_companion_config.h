#pragma once
// ============================================================
// PURPOSE: Configuration for the Companion App TCP server (companion.ini).
//          Fully independent of voip.ini/config.ini (InjConfig, mod_config.h)
//          and of the existing Mumble-plugin TCP server (mod_tcp_server.h) —
//          .
//
// Notes:
//   Core settings: bind/port, NDJSON line limit, rate
//   ceilings, Game.ini path override for the admin-list parser
//   and the derived on-disk paths every other companion_*
//   module needs.
//   companion.ini lives alongside voip.ini/config.ini — i.e. at
//   <dllDir>\TheIsleETUM\companion.ini (same folder tier as the
//   existing ETUM config; see mod_build_id.h's ISLE_ETUM_FOLDER).
//   [Rework — companion_links.ndjson removed] Per-player credential state
//   (mumble hash / machine hash / hash source / last-known IP) is
//   no longer its own standalone NDJSON store. It now lives inside
//   each player's own TheIsleETUM\data\players\<steamid>\player_data.json
//   — the same file mod_player_store.cpp already owns for identity
//   state — merged in alongside the existing fields rather than a
//   parallel file. See mod_companion_credentials.h/.cpp and
//   mod_player_store.h/.cpp for the merge-write mechanics.
//   [Rework — suspicious-activity report layout] Previously a single
//   shared log plus a per-player log living inside
//   TheIsleETUM\data\players\<steamid>\. Both now live under a
//   dedicated TheIsleETUM\data\reports\ folder, structured the same way
//   `players\` already is:
//             TheIsleETUM\data\reports\suspicious_activity.log            (shared)
//             TheIsleETUM\data\reports\<ip_address>\<steamid>_suspicious_activity.log
//   IP is the top-level grouping (not steamid) because the
//   anti-cheat scenario this exists for is "who else is
//   connecting from this address", which reads naturally as
//   browsing by IP first.
//   [New — voip_enabled] Whether this server's VOIP/Mumble linking subsystem
//   is in use at all is now an explicit, server-operator-controlled
//   toggle in companion.ini, rather than something the companion
//   app itself ever decides. When false, AUTH verification is
//   forced onto (steamId + machineHash + ip) regardless of whether
//   any Mumble link has ever been recorded for that player. When
//   true (default), verification requires (steamId + mumbleHash +
//   ip) once a mumble hash is on file for that player, falling back
//   to machineHash only until one is established. See
//   CompanionCredentialStore::VerifyAuth in mod_companion_credentials.cpp.
// ============================================================
#include <cstdint>
#include <string>
#include <vector>   // mapHeatmapThresholds

namespace ETUM::companion {

struct CompanionConfig {
    // ── [companion] ───────────────────────────────────────────────────────
    bool        enabled              = true;
    std::string bindAddress          = "0.0.0.0";
    int         port                 = 27021;
    int         maxConnections       = 600;
    int         connectionTimeoutSec = 30;
    // NDJSON lines can carry richer payloads (dino saves, config trees) than
    // the Mumble protocol's fixed 4096-byte MAX_LINE_BYTES — this is a
    // config value rather than a hardcoded constant,.
    int         maxLineBytes         = 65536;

    // [New] Server-operator-controlled: is this deployment's VOIP/Mumble
    // linking subsystem considered "in use" for the purposes of companion
    // auth? This is a deployment-wide decision, never something the
    // companion app itself can request or override — see VerifyAuth().
    bool        voipEnabled          = true;

    // ── [admin] ────────────────────────────────────────────────────
    // Path to the game's Game.ini, relative to this DLL's own directory
    // (Win64\), matching the existing DeriveServerLogPath() convention in
    // mod_main.cpp for TheIsle.log.
    std::string gameIniRelativePath   = "..\\..\\Saved\\Config\\WindowsServer\\Game.ini";
    int         adminListReloadSec   = 60;

    // ── [anticheat] ───────────────────────────────────────────────
    // ipMatchEnabled REMOVED — IP-match anti-cheat is a
    // hardcoded compile-time constant now (mod_companion_credentials.h's
    // kAntiCheatIpMatchEnabled), not a runtime config value, per the
    // project owner's own explicit instruction that it must require a rebuild to
    // disable.
    bool        allowLoopbackAlways  = true;  // 127.0.0.1/::1 never IP-mismatch

    // ── [ratelimit] —, non-admin/unlinked sessions only ────────────
    int         nonAdminMaxRequestsPerSec   = 20;
    int         nonAdminMaxInFlightRequests = 8;

    // ── [validation] — generic client-data validation ──────────────
    int         suspiciousPersonalLogRateLimitSec = 30; // per-player, after first violation

    // ── [points] ───────────────────────────────────────
    // Playtime accrual: pointsPerPlaytimeInterval granted to
    // a player once their OWN cumulative connected time (PlaytimeCache,
    // mod_companion_points.h) crosses another multiple of
    // playtimeIntervalMinutes — never a blanket "present right now, so
    // credit the whole tick" grant (that version rewarded connecting a
    // moment before a tick fired). playtimeAccrualTickSec is how often
    // PlaytimeAccrualThread wakes to measure each present player's REAL
    // elapsed connected time since their own last tick — a shorter tick
    // just makes both the playtime counter and the eventual point grant
    // more precise/responsive; it does not change how many points are
    // granted per interval of actual playtime.
    int         pointsPerPlaytimeInterval   = 1;
    int         playtimeIntervalMinutes     = 10;
    int         playtimeAccrualTickSec      = 60;

    // Content-creator watch-time accrual, driven by
    // the companion app's own WATCH_HEARTBEAT calls rather than a server
    // timer. watchHeartbeatIntervalSec is the cadence the app is expected
    // to call at (also used as the WatchTimeTracker overcounting cap, see
    // mod_companion_points.h); watchMilestoneMinutes/pointsPerWatchMilestone
    // set the grant schedule, same shape as the playtime pair above.
    int         watchHeartbeatIntervalSec   = 60;
    int         watchMilestoneMinutes       = 30;
    int         pointsPerWatchMilestone     = 5;

    // In-game event rewards — a fifth grant source
    // alongside the two above, driven by SnapshotCapture's own periodic
    // dino-state capture (mod_dino_restore.cpp's MaybeCaptureFromHeartbeat)
    // rather than a separate timer, since that already reads every
    // player's live growth/mutations/prime state on its own cadence — see
    // mod_event_rewards.h.
    // eventRewardsEnabled REMOVED — superseded by the
    // per-type RewardX/NotifyX FeatureId pairs in feature_toggle.ini (see
    // mod_features.h), which give finer control (reward vs. notify,
    // per-type) than one blanket switch ever did. The amount fields below
    // are unaffected — they're still "how many points," independent of
    // whether that type's Reward toggle is even on.
    // Growth crosses a multiple of this fraction (e.g. 0.25 -> 25/50/75%)
    // — NOT counting 100%, which is its own separate, larger bonus below,
    // since as requested it to be distinct from an ordinary
    // milestone. 0 or negative disables growth-milestone grants without
    // touching the 100%/mutation/prime ones.
    double      growthMilestoneStep            = 0.25;
    int         pointsPerGrowthMilestone        = 10;
    int         pointsForFullGrowth             = 25;
    // Only once PRIME is durable — growth >= 0.75 AND isEligiblePrime true
    // (the engine's own lock-in point),
    // not the moment
    // isEligiblePrime first flips true, which can still be a volatile,
    // not-yet-locked-in recomputation below 75% growth.
    int         pointsForPrimeAchieved          = 50;
    // Per SECRET/quest mutation requirement unlocked (e.g. Reniculate
    // Kidneys, Traumatic Thrombosis) — tracks
    // MutationRequirementsSnapshot::unlockRequiredMutations growing a new
    // entry, NOT a slot1..4 change. The original
    // design watched slot1..4 for "a new mutation," but the game already
    // hands out an ordinary mutation choice at every growth stage (two at
    // Prime) — slot1..4 changing at the same moment growth crosses a
    // milestone is completely normal and already covered by the growth
    // reward above; rewarding it again there was double-counting the same
    // event, not a second achievement. A NEW entry in unlockRequiredMutations
    // is the actual rare, quest-gated event worth its own reward.
    // The project's own explicit instruction: an
    // ordinary slot1..4 fill is NEVER rewarded or notified, ever — there
    // is deliberately no config value or toggle for it at all any more
    // (the old pointsPerMutationUnlock field, unused since the earlier
    // correction above, has been removed for real).
    int         pointsPerMutationRequirementUnlock = 20;

    // ── Vitals/nutrient LOW warnings — notification
    // only, no points; a heads-up, not an achievement. Two tiers per
    // vital: "warning" at vitalsWarningHighPct, "critical" at
    // vitalsWarningLowPct, each re-arming only once the vital recovers
    // back above the warning tier — so a player who keeps grazing near
    // 20% doesn't get spammed every capture tick, but a second real dip
    // later still notifies again.
    // vitalsWarningEnabled REMOVED — superseded by
    // FeatureId::VitalsWarnings (global) + a per-vital sub-toggle each
    // (hunger/thirst/oxygen/blood/nutrient) in feature_toggle.ini, per
    // the project's own request to split this further while keeping a
    // global on top. The two threshold values below are unaffected —
    // they're shared tuning, not on/off state.
    double      vitalsWarningHighPct          = 0.25;
    double      vitalsWarningLowPct           = 0.10;
    // Hunger/thirst have their own captured max
    // (maxHunger/maxThirst) — no assumption needed there. Oxygen, blood,
    // and the three nutrients (carbValue/proteinValue/lipidValue) do NOT —
    // no maxOxygen/maxBlood/maxNutrient field exists anywhere in
    // DinoFullSnapshot. This file previously assumed fixed values for all
    // three (100.0/100.0/25.0), but a single global number is wrong on its
    // face: max blood/oxygen/nutrient capacity scales per-dino (species,
    // growth stage), so one fixed constant would mean some dinos never
    // trip a warning and others are permanently stuck near it. There's
    // already a proven fix for exactly this in this codebase — see
    // mod_killfeed.h's PreDeathVitals.bloodPeak, which judges blood as "%
    // of the highest value this dino has shown THIS LIFE" instead of any
    // assumed max (an assumption that was tried once there too, and was
    // wrong). mod_event_rewards.cpp's vitals tracker now uses that same
    // self-calibrated-peak approach for oxygen, blood, and all three
    // nutrients — no config value needed here for any of them.

    // ── Prime condition (bPrimeCondition1..10) swap notifications ─────────
    // Notification only, no points. Reports each of the
    // engine's 10 individual FEligiblePrimeElder condition flags
    // flipping, NOT the
    // aggregate isEligiblePrime (that's pointsForPrimeAchieved above).
    // As specified: only notify on a SWAP (true on first-ever
    // observation is seeded silently, matching how every other tracker in
    // this file already seeds on first sight), and only notify a LOSS
    // (true->false) while growth < 0.75 — past that the community guide
    // the project owner supplied says the evaluation is already locked in, so a
    // flag changing afterward doesn't affect anything and would just be
    // noise. Gains always notify, no growth gate (a gain that happens to
    // land past 0.75 is still true information — it's specifically the
    // "why tell them about a loss that no longer matters" case this
    // guards against, not gains). Per-condition wording lives in
    // mod_event_rewards.cpp's own kPrimeConditionLabels table, not here —
    // see that table's own comment for the source (a community
    // prime-requirements guide) and for which slots are
    // tracked silently (no message either direction) per the project's own
    // choice.
    // primeConditionNotificationsEnabled REMOVED —
    // superseded by FeatureId::PrimeConditionNotifications (global) + a
    // per-slot sub-toggle each (1 through 10) in feature_toggle.ini, same
    // split as vitals warnings above.

    // ── [oauth] ────────
    // [New] Registered by the SERVER OPERATOR — one Twitch app + one
    // Google/YouTube app per DEPLOYMENT, shared by every connecting
    // player's companion app, rather than baked into the companion app's
    // own distributed source/binary the way an earlier revision did. That
    // earlier approach meant every copy of the app (and every zip anyone
    // shared while asking for help with it) carried a real, working OAuth
    // client secret in plain sight — this moves it here instead: the
    // companion app now asks GET_SESSION_INFO for these instead of ever
    // hardcoding them. Blank by default — Content Creator chat SENDING is
    // simply unavailable (viewers still see the embedded stream/chat
    // display, just can't send) until an operator fills these in; nothing
    // else about running a server requires this section at all. See the
    // comments in companion.ini for how to obtain
    // these values from Twitch's/Google's own developer consoles.
    //
    // Honest trade-off, not swept under the rug. This protocol (see
    // mod_companion_server.h) is plain TCP, not TLS — these values reach
    // every CONNECTING PLAYER's companion app in cleartext once they're
    // set, not just the server operator's own machine. That is a real
    // reduction in confidentiality compared to "only the operator ever
    // sees it" — but it is not a regression compared to what this project
    // was actually doing before (a real secret sitting in source handed to
    // literally anyone who received a copy of the app, e.g. for troubleshooting
    // help). This trades "visible to the whole internet forever, baked into
    // every copy of the app, never rotatable without a new build" for
    // "visible to players who connect to THIS operator's server, rotatable
    // by the operator at will, and never appearing in the distributed
    // source at all" — a meaningfully smaller and more controllable
    // exposure, not a fully solved one.
    std::string twitchClientId;
    std::string twitchClientSecret;
    std::string googleClientId;
    std::string googleClientSecret;

    // [New] A plain Google API key (starts "AIza…"), NOT part of the OAuth
    // app above — a separate, much simpler credential from Google Cloud
    // Console's Credentials page ("Create Credentials" -> "API key"),
    // needing no consent screen and no per-viewer sign-in at all. Used only
    // for the Data API's READ-ONLY lookups that don't need to act as any
    // particular viewer — resolving a livestream's live chat id, and
    // listing a playlist's own videos for the playlist track-selection
    // pane. Actually SENDING a chat message still needs a real signed-in
    // viewer's OAuth token above (posting as a specific person's identity
    // isn't something an API key can ever do) — this key only replaces the
    // OAuth token for the parts that were never about acting as anyone in
    // particular to begin with. Blank by default; those two read lookups
    // fall back to using the viewer's own OAuth token (the original
    // behavior) when this is unset.
    std::string youtubeApiKey;

    // ── Derived paths (populated by loadCompanionConfig) ─────────────────
    std::wstring companionIniPath;
    // TheIsleETUM\data\ — parent of players\,
    // reports\, affiliates\, misc\ (skins\ joins these in the same tier —
    // see mod_dino_skins.h's SkinPresetRegistry). Created FIRST, before
    // any of its subfolders below, since CreateDirectoryW does not create
    // missing parent directories. Loose top-level files (companion.ini,
    // config.ini, offsets.ini, TheIsleETUM.log) are deliberately NOT part
    // of this reorg and stay directly under TheIsleETUM\ — mumble_links.json
    // and bans.ndjson USED to be in that "stays loose" group too, but both
    // moved into data\misc\ (see linksPath in mod_config.cpp's
    // InjConfig, and bansPath below).
    std::wstring dataDir;
    std::wstring reportsDir;                  // TheIsleETUM\data\reports (moved under data\ — was TheIsleETUM\reports)
    std::wstring suspiciousActivityLogPath;   // TheIsleETUM\data\reports\suspicious_activity.log (shared)
    std::wstring gameIniFullPath;             // resolved absolute path (dllDir + gameIniRelativePath)
    std::wstring playersDir;                  // TheIsleETUM\data\players (moved under data\ — was TheIsleETUM\players) — mirrors InjConfig::playersDir, same physical folder — set from mod_main.cpp at init
    std::wstring miscDir;                     // TheIsleETUM\data\misc — new — holds map_calibration.ini/spawn_capture.json/party_codes.json/bans.ndjson below (mumble_links.json too, resolved in mod_config.cpp's InjConfig — same physical folder)

    // [RCON/Bans] bans.ndjson lives under miscDir above — moved under
    // data\misc\ (was directly under paDir, alongside
    // companionIniPath/reportsDir/playersDir) — see mod_companion_bans.h.
    std::wstring bansPath;

    // All three are per-player
    // subfolders under playersDir\<steamId>\ — see mod_dino_folders.h for
    // the full layout. Caps are configurable via companion.ini's
    // [dino_restore] section (mod_companion_config.cpp) so admins can
    // tune retention without a rebuild.
    //   Active: per-dino-life folder, capped individually.
    //   Dead:   SHARED cap across every folder under dead_dinos\ — oldest
    //           FOLDER (not file) evicted first once over cap.
    //   Stored: uncapped — deliberately player-curated, not auto-pruned.
    uint32_t dinoActiveSnapshotCapCount = 1000;
    uint64_t dinoActiveSnapshotCapBytes = 3ull * 1024 * 1024;      // 3 MB
    uint32_t dinoDeadSnapshotCapCount   = 10000;
    uint64_t dinoDeadSnapshotCapBytes   = 30ull * 1024 * 1024;     // 30 MB

    // [Live dino file — NEW] How often live_dino.json gets refreshed per
    // player, in milliseconds. Deliberately much tighter than the 60s
    // periodic snapshot cadence — see mod_dino_folders.h's own note on
    // why this file exists (live reference data + the authoritative
    // death signal (health OR blood reaching zero — blood is a second
    // health bar, see mod_dino_restore.cpp's death edge), both want to be
    // current, not minutes
    // stale). Default 5s — tune down if server perf allows tighter, or
    // up if many concurrent players make 5s too chatty.
    uint32_t dinoLiveUpdateIntervalMs = 5000;
    std::wstring affiliatesDir;               // TheIsleETUM\data\affiliates — moved under data\ — was TheIsleETUM\affiliates

    // Single small JSON file (not a
    // directory of per-player files like affiliatesDir — party codes are
    // a handful of bytes each, one flat {"steamId":"code",...} object is
    // plenty) holding every player's optional SET_PARTY_CODE value.
    std::wstring partyCodesFile;              // TheIsleETUM\data\misc\party_codes.json — moved under data\misc\ — was TheIsleETUM\party_codes.json

    // "Also per the project's own
    // note" — admin-configurable full override for servers that want a
    // fully open map: when true, GET_LIVE_MAP_POSITIONS returns every
    // online player regardless of the requested mode, skipping
    // party/species filtering entirely. Default false (opt-in), same
    // "safer default, admin explicitly opens it up" posture as this
    // project's other visibility-affecting flags.
    bool mapShowAllPlayers = false;

    // Per-mode admin toggle, independent of
    // mapShowAllPlayers above. "Show" (which mode(s) the map offers) is a
    // SERVER-side decision, not something the client gets to decide on
    // its own — the client (MapViewModel) reads these off GET_SESSION_INFO
    // and hides whichever mode a server has turned off, but
    // handleGetLiveMapPositions enforces this itself regardless of what
    // the client sends, same "never trust the client for anything
    // visibility-related" posture as mapShowAllPlayers/the filtering
    // logic that already lives entirely server-side. Both default true —
    // an operator opts OUT of a mode, rather than needing to opt in to
    // get the feature at all on a fresh install.
    bool mapPartyModeEnabled = true;
    bool mapSpeciesModeEnabled = true;

    // ── Density heatmap ─────────────────────────────────────────────────
    // Master switch. Off by default: it is a live view of where players
    // are, so it should be a deliberate choice by the server owner rather
    // than something that appears because the mod was updated.
    bool     mapHeatmapEnabled   = false;
    // When true, only admins receive heatmap data. The gate is server-side
    // either way — a client-side-only restriction on live player density
    // is not a restriction.
    bool     mapHeatmapAdminOnly = false;
    // Colour bands, as distinct-player counts. The FIRST value is the
    // floor below which nothing is emitted at all, so it is what keeps a
    // lone player from ever being locatable through this layer. Values
    // under 2 are rejected at load.
    std::vector<int32_t> mapHeatmapThresholds{ 10, 25, 50, 100, 200 };
    double   mapHeatmapCellSize    = 5000.0;
    double   mapHeatmapStampRadius = 7500.0;

    // ── Limits that used to be compiled in (all in companion.ini) ───────────────
    // [killfeed] max_cache_entries / live_vitals_ttl_ms
    uint32_t killFeedMaxCacheEntries   = 4096;      // most victims remembered at once; a log line is written beyond this
    uint32_t killFeedLiveVitalsTtlMs   = 600000;    // how long the last live vitals of a dino stay usable for a kill
    // [map] zone_max_spline_points / zone_min_radius (safety limits against misread game data)
    int32_t  mapZoneMaxSplinePoints    = 256;       // a zone outline with more points than this is treated as a misread
    double   mapZoneMinRadius          = 100.0;     // a zone smaller than this is treated as a misread
    // [skins] animation_* / screenshot_max_image_bytes
    uint32_t skinAnimationMinColors        = 2;
    uint32_t skinAnimationAdminMaxColors   = 32;
    uint32_t skinAnimationMinDurationMs    = 500;
    uint32_t skinAnimationMaxDurationMs    = 600000;
    uint32_t skinScreenshotMaxImageBytes   = 4u * 1024u * 1024u;
    // [dino_storage] identity_growth_drop_threshold / stored_load_growth_threshold
    double   dinoIdentityGrowthDropThreshold = 0.05;   // growth falling by more than this means a different dino
    double   dinoStoredLoadGrowthThreshold   = 0.27;   // growth at or above this displaces the live dino when loading a stored one

    // How often (ms) the companion app re-requests live map positions.
    // Sent to the client in GET_SESSION_INFO so map responsiveness is an
    // operator setting rather than something baked into the app build.
    //
    // This bounds how often the client ASKS, not how fresh the answer is.
    // Positions are served from the capture cache, which refreshes every
    // dinoLiveUpdateIntervalMs — polling faster than that just re-fetches
    // identical values. Lower both together for genuinely faster dots, and
    // keep in mind each capture is a real engine call plus a live_dino.json
    // write per online player, so it is the more expensive of the two.
    uint32_t mapRefreshIntervalMs = 1000;

    // Player-authored waypoints, visible to the author and
    // their party (the same party rule the map's "party" mode uses — live
    // GroupId or a matching party code). Off makes ADD/DELETE return
    // DISABLED and GET return an empty list, so a client on a server with
    // the feature off degrades to "nobody has any" rather than erroring.
    bool     waypointsEnabled = true;
    // Per-player rather than global, so one player can't deny the feature
    // to everyone else by filling the file.
    uint32_t waypointsMaxPerPlayer = 20;

    // Whether players may share a waypoint with their party at all.
    // Waypoints themselves are always available; this only gates the
    // per-waypoint sharing opt-in, which is off by default on every
    // waypoint regardless.
    bool     waypointsSharingAllowed = true;

    // [Map zones] Live migration / mass-migration / patrol / sanctuary
    // overlay. ON by default — migration locations are common knowledge in
    // practice, so the useful default is the one most servers want, and an
    // operator who disagrees turns it off.
    bool     mapZonesEnabled = true;

    // ── Map calibration (SERVER-AUTHORITATIVE) ───────────────────────
    // The bounds that map raw world coordinates onto gateway-map.webp's
    // pixel space. These live on the server rather than per-client
    // because they describe the MAP IMAGE, which is the same for
    // everyone — a calibration that differed between players would mean
    // they disagreed about where a shared waypoint is.
    //
    // Stored in TheIsleETUM\\data\\misc\\map_calibration.ini (moved under
    // data\misc\ — was TheIsleETUM\\map_calibration.ini),
    // separate from companion.ini because the server REWRITES it whenever
    // an admin calibrates, and rewriting companion.ini would destroy its
    // comments.
    //
    // Clients cache their own copy and only re-download when the
    // revision changes, so this costs one comparison per session rather
    // than ongoing traffic. Bump the revision on every save, or clients
    // will keep their stale copy.
    double   mapCalMinX = -507860.8430878579;
    double   mapCalMaxX =  607729.1012276281;
    double   mapCalMinY = -608355.0558928575;
    double   mapCalMaxY =  507661.9965560145;
    uint32_t mapCalRevision = 0;

    // When an admin calibrates from 3+ readings the app solves a full affine
    // (pixelX = a*wx + b*wy + c ; pixelY = d*wx + e*wy + f - it absorbs a slightly rotated map image, which the four
    // axis-aligned bounds above cannot) and sends it together with the readings it was solved from. The bounds are still
    // kept, derived from the affine's diagonal, so an older app without this feature still shows a sensible map.
    // hasAffine == false means "bounds only" - exactly the old behaviour.
    struct MapCalPoint { double wx = 0, wy = 0, px = 0, py = 0; bool on = true; };
    bool     mapCalHasAffine = false;
    double   mapCalAffine[6] = { 0, 0, 0, 0, 0, 0 };
    std::vector<MapCalPoint> mapCalPoints;          // the readings behind the affine (admin tooling; <= 64)
    std::wstring mapCalibrationFile;          // TheIsleETUM\\data\\misc\\map_calibration.ini

    // "capture" (default) or "heartbeat" — which position read the live
    // map serves. See handleGetLiveMapPositions for the trade-off; in
    // short, capture is verified-correct but only as fresh as
    // live_update_interval_ms, heartbeat is 50ms-fresh but is the read
    // that previously reported positions ~10x too large. Anything other
    // than the exact string "heartbeat" is treated as "capture", so a
    // typo fails safe onto the verified source.
    std::string mapPositionSource = "capture";

    // [Dino Storage — NEW] Every player starts with dinoStorageDefaultSlots
    // storage slots for free. Points Shop lets them buy additional slots,
    // one at a time, at dinoStoragePointsPerSlot points each, up to
    // dinoStorageMaxSlots total (default + purchased combined) — person's
    // own numbers: default 2, 50 points/slot, max left generous/configurable
    // rather than a specific number the project owner gave. See mod_dino_folders.h's
    // DinoStorageSlotsCache for the persisted purchased-slot count this
    // caps against.
    uint32_t dinoStorageDefaultSlots    = 2;
    uint32_t dinoStorageMaxSlots        = 10;
    int64_t  dinoStoragePointsPerSlot   = 50;

    // Two independent
    // skin sources, as specified:
    //   - Admin-defined presets (mod_dino_skins.h's SkinPresetRegistry) —
    //     each has its OWN price set by the admin when the preset file is
    //     created; defaultPresetPointsCost is only the value pre-filled
    //     into a freshly-seeded example preset file, not a global price
    //     enforced at purchase time. Presets are buy-only from the Point
    //     Shop's Skin Shop page — never apply-able from there, only from
    //     the separate Skins page once owned (client-side split; see
    //     IsleCompanion's SkinShopViewModel vs SkinsViewModel).
    //   - Player-made custom skins — back to a ONE-TIME UNLOCK (the
    //     project owner's wording: "should be a unlock like before")
    //     rather than an incremental per-slot purchase.
    //     customSkinUnlockPointsCost is charged ONCE
    //     (UNLOCK_CUSTOM_SKINS); a successful unlock grants exactly
    //     customSkinSlotCount save slots. The
    //     project owner's follow-up: "players should be able to buy more slots
    //     with a cap" — so customSkinSlotCount is now just the INITIAL
    //     grant, not a hard ceiling; customSkinExtraSlotPointsCost buys
    //     one more beyond that (only once already unlocked — see
    //     handleBuyCustomSkinSlot's own CUSTOM_SKINS_NOT_UNLOCKED check),
    //     up to customSkinMaxSlots total (initial grant + purchased extra
    //     combined) — same "default free, buy more, capped" shape as
    //     dinoStorageDefaultSlots/dinoStoragePointsPerSlot/
    //     dinoStorageMaxSlots above, deliberately.
    //     customSkinsEnabled is still an admin kill-switch for the whole
    //     custom-skin system (existing saved slots go inert too when off,
    //     not just new unlocks — unchanged reasoning from earlier passes).
    bool     customSkinsEnabled          = true;
    uint32_t customSkinSlotCount         = 2;
    uint32_t customSkinMaxSlots          = 6;
    int64_t  customSkinUnlockPointsCost  = 5000;
    int64_t  customSkinExtraSlotPointsCost = 1000;
    int64_t  defaultPresetPointsCost     = 500;

    // See mod_skin_animation.h. companion.ini [skins].
    //   animatedSkinsUnlockPointsCost - one-time price of the separate animated-skins unlock.
    //   skinAnimationIntervalMs       - how often the animator thread runs (clamped 30..5000; default 100 = 10 Hz,
    //       raised from 500 because 2 Hz looked choppy next to the app preview). Each pass
    //       writes only the fields whose 8-bit colour changed; every write replicates to every client that
    //       can see the dino, so raise this rate gradually and watch.
    //   skinAnimationMaxActive        - most dinos animated at once (0 = no cap); extras hold their last frame.
    //   skinAnimationNeedOtherPlayers - skip the whole pass while only one player is online. Default OFF:
    //       a lone player still sees their own dino, it saves almost nothing, and it made a skin look broken
    //       when testing alone.
    //   animatedSkinMaxColors         - colours per animation for PLAYER-made skins (clamped 2..32, default 5).
    //       Admin-authored presets are not limited by it. Reserved until player-made animated slots exist.
    int64_t  animatedSkinsUnlockPointsCost = 5000;
    uint32_t skinAnimationIntervalMs       = 100;
    uint32_t skinAnimationMaxActive        = 8;
    bool     skinAnimationNeedOtherPlayers = false;
    uint32_t animatedSkinMaxColors         = 5;
    std::wstring skinsDir;                     // TheIsleETUM\data\skins — moved under data\ (was TheIsleETUM\skin_presets); the PARENT of Presets\/Content_Creators\/Legacy\ — see mod_dino_skins.h's SkinPresetRegistry::LoadOrSeed

    // This project used to refuse a
    // saved/applied custom skin whose palette exactly matched a known
    // preset's or affiliate's skin (IsColorPaletteProtected, formerly in
    // mod_dino_skins.cpp). That check has been removed.
    //
    // presetProtectionEnabled and affiliateProtectionEnabled below are now
    // INERT — nothing reads them — kept only so an existing companion.ini
    // still loads and the admin config view doesn't lose a row it expects.
    //
    // *** ADMIN WARNING ***: with the guard gone, a player CAN use the
    // custom skin editor to exactly recreate the colours of any Point Shop
    // preset (paid or not) or any content creator's affiliate skin. There
    // is no server-side protection against this. If preset/affiliate skin
    // exclusivity matters for your server, be aware it is not enforced.
    //
    // protectionColorTolerance was an earlier, looser "too similar" radius
    // that predates the exact-match version above — already unused before
    // the removal, kept for the same companion.ini-compatibility reason.
    bool     presetProtectionEnabled    = true;
    bool     affiliateProtectionEnabled = true;
    double   protectionColorTolerance   = 0.08;

    // ── Operator-facing tunables ───────────────────────────
    // Externalized because a server owner has a real reason to change them:
    // disk usage, capacity, or how much history players get. Deliberately
    // NOT everything that was hardcoded — see the audit note in
    // for the constants that stay compiled in because
    // changing them breaks correctness rather than tuning behaviour.

    // How often a timestamped historical snapshot is filed per player, on
    // top of the always-current live_dino.json. Directly proportional to
    // disk usage: tighter means finer-grained restores and more files.
    uint32_t snapshotIntervalMs = 60000;

    // How many historical snapshots are kept per player before the oldest
    // is dropped. With the default interval that is the last ~50 minutes of
    // that dino's life available to restore from.
    uint32_t snapshotRingCapacity = 50;

    // How many dead dinos a player may keep flagged as favourites — the
    // per-player cap that stops dead_dinos\ growing without bound.
    uint32_t maxFavoriteDeadDinos = 10;

    // How often the zone overlay re-walks the object array to pick up map
    // changes. The walk is off-thread, so this trades freshness after a map
    // change against periodic work, not against request latency.
    uint32_t mapZoneRediscoverIntervalMs = 10 * 60 * 1000;

    // Trail length per player on the heatmap, in points. Memory and visual
    // density; purely presentational.
    uint32_t heatmapMaxTrailPoints = 256;

    // ── Kill feed ───────────────────────────────────────────────────────
    // Master switch for kill attribution (mod_killfeed.h). When false the
    // ApplyDamage hook is never installed at all, so the cost is zero
    // rather than merely unused — this is the only hook in the project that
    // sits on a combat code path, so it should be genuinely absent when an
    // operator turns it off, not just inert.
    bool     killfeedEnabled = true;

    // How long after a player's last direct hit a death still counts as
    // theirs. Measured hit -> DEATH DETECTION, not hit -> death: the death
    // edge is polled (dinoLiveUpdateIntervalMs, 5s by default) so it can be
    // up to that much later than the death itself. The design doc's own
    // combat window is 20s; 30s here is that plus room for the poll lag,
    // rather than a different policy.
    uint32_t killfeedAttributionWindowMs = 30000;

    // How long a cached hit lives before the sweep drops it. Kept above the
    // attribution window on purpose — see mod_killfeed.cpp's CacheTtlMs for
    // why an already-expired-but-present entry is more useful than an
    // absent one when debugging this live.
    uint32_t killfeedCacheTtlMs = 60000;

    // Size cap for reports\killfeed.ndjson. On exceeding it the newest half
    // is kept and the older half dropped (mod_killfeed.cpp's
    // TrimKillLogIfOversized) — NOT a delete-and-start-over, since an admin
    // chasing a griefer wants the history. 0 disables trimming entirely.
    uint64_t killfeedLogMaxBytes = 8ull * 1024 * 1024;   // 8 MB

    // When a death has no killer from EITHER source, explain it from a
    // depleted vital on the death snapshot instead of falling straight
    // through to "Unknown cause".
    bool killfeedInferEnvironmentalCause = true;

    // How empty hunger or thirst must be, as a percent of that dino's own
    // max, to be named as the cause. A fraction because maxHunger is
    // growth-scaled per dino.
    uint32_t killfeedDepletionThresholdPct = 2;

    // The same question for oxygen and blood, which carry no max field in
    // the snapshot and so are judged against this absolute floor.
    float killfeedDepletionFloor = 1.0f;

    // How low blood must be, as a percent of the highest blood ever seen on
    // that dino, to call bleeding out the cause. Looser than the hunger and
    // thirst threshold because the blood sample can be a full poll interval
    // old — see mod_killfeed.h's PreDeathVitals.
    uint32_t killfeedBloodCriticalPct = 25;

    // Ceiling on how many rows one ADMIN_QUERY_KILLFEED call can return,
    // regardless of what the client asks for. Server-side, same "never
    // trust the client for anything that costs the server work" posture as
    // the rate limits above.
    uint32_t killfeedQueryMaxRows = 500;
};

// Loads companion.ini from `paDir` (the same folder voip.ini/config.ini
// already live in, e.g. TheIsleETUM\). `dllDir` is used to resolve
// gameIniFullPath. Returns true even if companion.ini is absent — safe
// defaults apply, matching every other loader in this project.
bool loadCompanionConfig(const std::wstring& dllDir, const std::wstring& paDir, CompanionConfig& cfg);

extern CompanionConfig g_companionCfg;

} // namespace ETUM::companion
