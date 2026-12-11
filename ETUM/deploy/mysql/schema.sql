-- ============================================================
-- ETUM MySQL storage schema
-- Target: MariaDB / MySQL, InnoDB.
-- See docs/ and for the full
-- design writeup (why each table is shaped the way it is, what it
-- replaces under data\players\<steamId64>\).
--
-- Run once against an empty database named in config.ini [data]
-- mysql_database (default isle_ETUM). Safe to re-run: every statement
-- is CREATE TABLE IF NOT EXISTS.
--
-- No table here stores a JSON blob any more, and every
-- per-player table has ONE ROW PER PLAYER (only the append-only logs - sessions,
-- chat, points ledger, positions - have a row per event). Everything that used to be
-- one JSON column (watchtime, point totals, skins, camera curves, session detail) is
-- real columns. Where the set of keys is open-ended (a creator, a point source, an
-- owned preset, a custom skin slot) the column is added to the table automatically
-- the first time it appears, so those tables list only their fixed columns here.
-- The PlayerStore API still hands whole JSON payloads around (that is what the file
-- backend stores); mod_player_store.cpp splits them into columns on write and
-- rebuilds the same JSON on read.
--
-- Snapshot storage (config.ini snapshot_storage_mode): player_dino_snapshots is
-- the "blob" layout, player_dino_snapshot_fields the "wide" layout. The mod's
-- first-run auto-fill creates only the one matching the configured mode;
-- running this file by hand creates both (the unused one just stays empty).
-- ============================================================

-- ── Identity / current-state tables ─────────────────────────────────────
-- One row per player, upserted in place. Together these replace
-- player_data.json, playtime.json, watchtime.json, point_totals.json,
-- dino_storage.json and skins.json.

CREATE TABLE IF NOT EXISTS players (
    steam_id64      CHAR(17)     NOT NULL PRIMARY KEY,
    display_name    VARCHAR(255) NOT NULL DEFAULT '',
    is_admin_cred   TINYINT(1)   NOT NULL DEFAULT 0,
    last_seen       DATETIME(3)  NULL,
    points          BIGINT       NOT NULL DEFAULT 0,
    -- companion credential fields (mod_companion_credentials.h)
    mumble_hash     VARCHAR(64)  NOT NULL DEFAULT '',
    machine_hash    VARCHAR(64)  NOT NULL DEFAULT '',
    hash_source     VARCHAR(16)  NOT NULL DEFAULT '', -- "mumble" | "machine" | ""
    last_known_ip   VARCHAR(45)  NOT NULL DEFAULT ''  -- IPv4 or IPv6
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS player_playtime (
    steam_id64              CHAR(17) NOT NULL PRIMARY KEY,
    playtime_total_sec      BIGINT   NOT NULL DEFAULT 0,
    confirmed_playtime_sec  BIGINT   NOT NULL DEFAULT 0,
    CONSTRAINT fk_playtime_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS player_dino_storage (
    steam_id64       CHAR(17) NOT NULL PRIMARY KEY,
    purchased_slots  INT      NOT NULL DEFAULT 0,
    CONSTRAINT fk_dino_storage_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces watchtime.json. ONE ROW PER PLAYER. Each creator the player has watched is
-- two columns, "<creatorId>__rawSec" and "<creatorId>__confirmedSec" (seconds), added
-- to this table automatically the first time that creator shows up - which is why only
-- steam_id64 is listed here.
CREATE TABLE IF NOT EXISTS player_watchtime (
    steam_id64  CHAR(17) NOT NULL PRIMARY KEY,
    CONSTRAINT fk_watchtime_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces point_totals.json. ONE ROW PER PLAYER. Each point source is one column
-- holding its running total: "playtime", "admin_grant", "admin_deduct",
-- "watchtime:<creatorId>", "shop:<item>" ... Columns are added automatically the first
-- time a source shows up, which is why only steam_id64 is listed here.
CREATE TABLE IF NOT EXISTS player_point_totals (
    steam_id64  CHAR(17) NOT NULL PRIMARY KEY,
    CONSTRAINT fk_point_totals_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces skins.json. ONE ROW PER PLAYER. The settings are the fixed columns below.
-- Added automatically as they appear: one column "owned:<presetFileName>" per owned
-- Point Shop preset (value = its position in the order they were bought), and per custom
-- skin slot N the columns slotN_saved, slotN_share_code and slotN_<color>_<r|g|b|a>
-- (10 colors x 4 channels).
CREATE TABLE IF NOT EXISTS player_skins (
    steam_id64             CHAR(17)     NOT NULL PRIMARY KEY,
    custom_skins_unlocked  TINYINT(1)   NOT NULL DEFAULT 0,
    purchased_extra_slots  INT          NOT NULL DEFAULT 0,
    reapply_on_login       TINYINT(1)   NOT NULL DEFAULT 0,
    reapply_on_respawn     TINYINT(1)   NOT NULL DEFAULT 0,
    animated_skins_unlocked TINYINT(1)  NOT NULL DEFAULT 0,
    animation_enabled      TINYINT(1)   NOT NULL DEFAULT 1,
    active_type            VARCHAR(16)  NULL, -- NULL = no active skin | 'preset' | 'custom'
    active_preset_id       VARCHAR(255) NULL, -- only when active_type = 'preset'
    active_slot_index      INT          NULL, -- only when active_type = 'custom'
    CONSTRAINT fk_skins_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces camera_curves.json (Advanced_Boom camera curve sampling). One row per
-- player; the 8 sampled curves x 5 values are 40 real columns named
-- <CurveName>_0 .. _4 (all NULL for a curve that wasn't sampled).
CREATE TABLE IF NOT EXISTS player_camera_curves (
    steam_id64    CHAR(17)     NOT NULL PRIMARY KEY,
    dino_class    VARCHAR(255) NULL,
    age           DOUBLE       NULL,
    sampled_utc   VARCHAR(32)  NULL,
    HorizontalCameraYawOffset_0                          DOUBLE NULL,
    HorizontalCameraYawOffset_1                          DOUBLE NULL,
    HorizontalCameraYawOffset_2                          DOUBLE NULL,
    HorizontalCameraYawOffset_3                          DOUBLE NULL,
    HorizontalCameraYawOffset_4                          DOUBLE NULL,
    DownwardsCameraYawOffset_0                           DOUBLE NULL,
    DownwardsCameraYawOffset_1                           DOUBLE NULL,
    DownwardsCameraYawOffset_2                           DOUBLE NULL,
    DownwardsCameraYawOffset_3                           DOUBLE NULL,
    DownwardsCameraYawOffset_4                           DOUBLE NULL,
    UpwardsCameraYawOffset_0                             DOUBLE NULL,
    UpwardsCameraYawOffset_1                             DOUBLE NULL,
    UpwardsCameraYawOffset_2                             DOUBLE NULL,
    UpwardsCameraYawOffset_3                             DOUBLE NULL,
    UpwardsCameraYawOffset_4                             DOUBLE NULL,
    Up45CameraYawOffset_0                                DOUBLE NULL,
    Up45CameraYawOffset_1                                DOUBLE NULL,
    Up45CameraYawOffset_2                                DOUBLE NULL,
    Up45CameraYawOffset_3                                DOUBLE NULL,
    Up45CameraYawOffset_4                                DOUBLE NULL,
    HorizontalCameraYawOffsetZoomed_0                    DOUBLE NULL,
    HorizontalCameraYawOffsetZoomed_1                    DOUBLE NULL,
    HorizontalCameraYawOffsetZoomed_2                    DOUBLE NULL,
    HorizontalCameraYawOffsetZoomed_3                    DOUBLE NULL,
    HorizontalCameraYawOffsetZoomed_4                    DOUBLE NULL,
    DownwardsCameraYawOffsetZoomed_0                     DOUBLE NULL,
    DownwardsCameraYawOffsetZoomed_1                     DOUBLE NULL,
    DownwardsCameraYawOffsetZoomed_2                     DOUBLE NULL,
    DownwardsCameraYawOffsetZoomed_3                     DOUBLE NULL,
    DownwardsCameraYawOffsetZoomed_4                     DOUBLE NULL,
    UpwardsCameraYawOffsetZoomed_0                       DOUBLE NULL,
    UpwardsCameraYawOffsetZoomed_1                       DOUBLE NULL,
    UpwardsCameraYawOffsetZoomed_2                       DOUBLE NULL,
    UpwardsCameraYawOffsetZoomed_3                       DOUBLE NULL,
    UpwardsCameraYawOffsetZoomed_4                       DOUBLE NULL,
    Up45CameraYawOffsetZoomed_0                          DOUBLE NULL,
    Up45CameraYawOffsetZoomed_1                          DOUBLE NULL,
    Up45CameraYawOffsetZoomed_2                          DOUBLE NULL,
    Up45CameraYawOffsetZoomed_3                          DOUBLE NULL,
    Up45CameraYawOffsetZoomed_4                          DOUBLE NULL,
    CONSTRAINT fk_camera_curves_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ── Log tables ───────────────────────────────────────────────────────────
-- Unbounded, append-only, one row per event. Each gets its OWN table
-- specifically so it can be pruned/truncated independently of everything
-- else — e.g. `TRUNCATE TABLE player_positions;` or
-- `DELETE FROM player_sessions WHERE event_ts < DATE_SUB(NOW(), INTERVAL 90 DAY);`
-- without touching player state or any other log. None of these cascade
-- from a players row being removed — this project never deletes a known
-- player, but these tables shouldn't silently lose history if that ever
-- changes.

-- Replaces sessions.ndjson. One row per event; the event's own fields are real
-- columns instead of a detail_json copy (was a JSON blob). Which columns are
-- filled depends on event_type: connect = display_name/is_admin,
-- disconnect = safe_logged, mumble_link = cert_hash/linked_without_ip,
-- companion_auth = ip/success.
CREATE TABLE IF NOT EXISTS player_sessions (
    id                 BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64         CHAR(17)     NOT NULL,
    event_type         VARCHAR(32)  NOT NULL, -- "connect" | "disconnect" | "mumble_link" | "mumble_unlink" | "companion_auth"
    event_ts           DATETIME(3)  NOT NULL,
    display_name       VARCHAR(255) NULL,
    is_admin           TINYINT(1)   NULL,
    safe_logged        TINYINT(1)   NULL,
    cert_hash          VARCHAR(128) NULL,
    linked_without_ip  TINYINT(1)   NULL,
    ip                 VARCHAR(64)  NULL,
    success            TINYINT(1)   NULL,
    KEY idx_sessions_player_ts (steam_id64, event_ts),
    CONSTRAINT fk_sessions_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces points_ledger.ndjson. This is the audit trail behind
-- players.points — never rewritten, only appended, same as the file was.
CREATE TABLE IF NOT EXISTS player_points_ledger (
    id          BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64  CHAR(17)    NOT NULL,
    event_ts    DATETIME(3) NOT NULL,
    source      VARCHAR(64) NOT NULL, -- "playtime" | "watchtime:<creatorId>" | "admin_grant" | "admin_deduct" | ...
    delta       BIGINT      NOT NULL,
    balance     BIGINT      NOT NULL, -- balance AFTER this change
    reason      TEXT        NULL,
    KEY idx_ledger_player_ts (steam_id64, event_ts),
    CONSTRAINT fk_ledger_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces chat_log.txt. onChat() builds a small structured payload
-- (ts/senderName/messageText/chatMode/isAdmin) specifically so this
-- table can have real columns instead of parsing a pre-formatted
-- "[ts] [mode] name: text" display line back apart; the file path
-- still produces that exact same display line from the same payload,
-- just formatted at write time instead of at call-site time (see
-- mod_player_store.cpp's onChat/processItem).
CREATE TABLE IF NOT EXISTS player_chat_log (
    id             BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64     CHAR(17)     NOT NULL,
    sender_name    VARCHAR(255) NOT NULL,
    event_ts       DATETIME(3)  NOT NULL,
    chat_mode      VARCHAR(16)  NOT NULL, -- "Spatial" | "Global" | "Admin" | "Logging"
    is_admin       TINYINT(1)   NOT NULL DEFAULT 0,
    message_text   TEXT         NOT NULL,
    KEY idx_chat_log_player_ts (steam_id64, event_ts),
    CONSTRAINT fk_chat_log_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ============================================================
-- scope expansion — full data\ coverage (everything
-- except data\reports\, which stays file-only no matter what, and
-- data\misc\spawn_capture.json, which stays file-only because it's a
-- per-build/per-host binary offset cache loaded before hooks install —
-- not player or server state in the sense the rest of data\ is).
--
-- Design writeup: docs/ "data\ full coverage" +
-- .md. Same "replace, not mirror" contract as
-- everything above: when FeatureId::MySQLMirroring is on, MySQL is the
-- PRIMARY source for these too, not a mirror — the physical folder/file
-- stops being written/read at all. When off, the raw file is exactly as
-- it always was.
-- ============================================================

-- ── Dino snapshots / lives ──────────────────────────────────────────────
-- Two tables, mirroring the file system's own split: a FOLDER (the life
-- itself — exists as soon as GetOrCreateActiveDinoFolder mints it, before
-- any capture has happened, and carries the snapshotkey sidecar file) and
-- the FILES inside it (each capture). One table each:
--
-- player_dino_lives = the folder: one row per base_name, current state +
-- snapshot key. A state transition (active -> dead/stored/tempstore,
-- tempstore -> stored/active) is a single-row UPDATE, matching the file
-- version's "rename the folder in place" semantics (mod_dino_folders.h
-- even more directly than a per-snapshot-row state would —
-- the snapshots underneath don't need to know or care that their life
-- changed state, same as files inside a renamed folder don't change.
CREATE TABLE IF NOT EXISTS player_dino_lives (
    steam_id64     CHAR(17)     NOT NULL,
    base_name      VARCHAR(160) NOT NULL, -- "<Species>_<SpawnDate>"
    state          ENUM('active','dead','stored','tempstore') NOT NULL,
    snapshot_key   VARCHAR(64)  NOT NULL DEFAULT '',
    created_at     DATETIME(3)  NOT NULL,
    PRIMARY KEY (steam_id64, base_name),
    KEY idx_lives_player_state (steam_id64, state),
    CONSTRAINT fk_dino_lives_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces players\<steamId>\live_dino.json — a single always-overwritten
-- row, updated frequently (see mod_dino_restore.cpp kLiveUpdateIntervalMs),
-- NOT part of the capped snapshot history and never moved/renamed on
-- death/store/load. Added on the project owner's explicit instruction
-- that this file needed covering too, after initially being scoped out as
-- a possible conflict with the separate, concurrently-in-flight tick-rate
-- work; the person confirmed this migration takes priority since the
-- tick-rate work can't be tested without it.
--
-- Same 173 real columns as player_dino_snapshot_fields (redesigned
-- from a JSON payload_json blob, for the same "every JSON
-- field should be its own column, not buried in a blob" reason — see
-- that table's own comment for the full column-naming/typing rationale,
-- which applies identically here since this is the exact same
-- DinoFullSnapshot shape, just one always-current row instead of history.
CREATE TABLE IF NOT EXISTS player_live_dino (
    steam_id64    CHAR(17) NOT NULL PRIMARY KEY,
    capturedAtMs                                     DOUBLE NULL,
    captureReason                                    VARCHAR(255) NULL,
    steamId                                          VARCHAR(32) NULL,
    characterPtr                                     VARCHAR(32) NULL,
    dino_key                                         DOUBLE NULL,
    dino_id                                          DOUBLE NULL,
    mateId                                           DOUBLE NULL,
    mateName                                         VARCHAR(255) NULL,
    classPath                                        VARCHAR(512) NULL,
    ancestors                                        TEXT NULL,
    customizer_isFemale                              TINYINT(1) NULL,
    customizer_skinVariation                         DOUBLE NULL,
    customizer_patternIndex                          DOUBLE NULL,
    customizer_themeIndex                            DOUBLE NULL,
    customizer_maleDisplayColor_r                    DOUBLE NULL,
    customizer_maleDisplayColor_g                    DOUBLE NULL,
    customizer_maleDisplayColor_b                    DOUBLE NULL,
    customizer_maleDisplayColor_a                    DOUBLE NULL,
    customizer_markingsColor_r                       DOUBLE NULL,
    customizer_markingsColor_g                       DOUBLE NULL,
    customizer_markingsColor_b                       DOUBLE NULL,
    customizer_markingsColor_a                       DOUBLE NULL,
    customizer_bodyColor_r                           DOUBLE NULL,
    customizer_bodyColor_g                           DOUBLE NULL,
    customizer_bodyColor_b                           DOUBLE NULL,
    customizer_bodyColor_a                           DOUBLE NULL,
    customizer_flankColor_r                          DOUBLE NULL,
    customizer_flankColor_g                          DOUBLE NULL,
    customizer_flankColor_b                          DOUBLE NULL,
    customizer_flankColor_a                          DOUBLE NULL,
    customizer_underbellyColor_r                     DOUBLE NULL,
    customizer_underbellyColor_g                     DOUBLE NULL,
    customizer_underbellyColor_b                     DOUBLE NULL,
    customizer_underbellyColor_a                     DOUBLE NULL,
    customizer_teethColor_r                          DOUBLE NULL,
    customizer_teethColor_g                          DOUBLE NULL,
    customizer_teethColor_b                          DOUBLE NULL,
    customizer_teethColor_a                          DOUBLE NULL,
    customizer_mouthColor_r                          DOUBLE NULL,
    customizer_mouthColor_g                          DOUBLE NULL,
    customizer_mouthColor_b                          DOUBLE NULL,
    customizer_mouthColor_a                          DOUBLE NULL,
    customizer_clawsColor_r                          DOUBLE NULL,
    customizer_clawsColor_g                          DOUBLE NULL,
    customizer_clawsColor_b                          DOUBLE NULL,
    customizer_clawsColor_a                          DOUBLE NULL,
    customizer_detail1Color_r                        DOUBLE NULL,
    customizer_detail1Color_g                        DOUBLE NULL,
    customizer_detail1Color_b                        DOUBLE NULL,
    customizer_detail1Color_a                        DOUBLE NULL,
    customizer_eyesColor_r                           DOUBLE NULL,
    customizer_eyesColor_g                           DOUBLE NULL,
    customizer_eyesColor_b                           DOUBLE NULL,
    customizer_eyesColor_a                           DOUBLE NULL,
    customizer_skinCode                              VARCHAR(255) NULL,
    location_x                                       DOUBLE NULL,
    location_y                                       DOUBLE NULL,
    location_z                                       DOUBLE NULL,
    yaw                                              DOUBLE NULL,
    growth                                           DOUBLE NULL,
    health                                           DOUBLE NULL,
    stamina                                          DOUBLE NULL,
    hunger                                           DOUBLE NULL,
    thirst                                           DOUBLE NULL,
    oxygen                                           DOUBLE NULL,
    blood                                            DOUBLE NULL,
    lockedDamage                                     DOUBLE NULL,
    maxStamina                                       DOUBLE NULL,
    maxHunger                                        DOUBLE NULL,
    maxThirst                                        DOUBLE NULL,
    groupId                                          DOUBLE NULL,
    mouthGore                                        DOUBLE NULL,
    bleedingDamages                                  TEXT NULL,
    bleedingTimers                                   TEXT NULL,
    vomitDuration                                    DOUBLE NULL,
    nutrients_carbValue                              DOUBLE NULL,
    nutrients_proteinValue                           DOUBLE NULL,
    nutrients_lipidValue                             DOUBLE NULL,
    nutrients_lastNutrientEaten                      DOUBLE NULL,
    nutrients_malnutrition                           TINYINT(1) NULL,
    nutrients_bonesValue                             DOUBLE NULL,
    nutrients_cannibalValue                          DOUBLE NULL,
    nutrients_magyValue                              DOUBLE NULL,
    nutrients_rottenFleshValue                       DOUBLE NULL,
    nutrients_mushroomsValue                         DOUBLE NULL,
    headFracturedHealth                              DOUBLE NULL,
    bodyFracturedHealth                              DOUBLE NULL,
    legsFracturedHealth                              DOUBLE NULL,
    dietMeter                                        DOUBLE NULL,
    special1                                         DOUBLE NULL,
    hallucinationMeter                               DOUBLE NULL,
    negativeEffects_slovenly                         TINYINT(1) NULL,
    negativeEffects_fluidDeficient                   TINYINT(1) NULL,
    negativeEffects_hasCataracts                     TINYINT(1) NULL,
    negativeEffects_glassBones                       TINYINT(1) NULL,
    negativeEffects_isSickState                      TINYINT(1) NULL,
    negativeEffects_isHeadFractured                  TINYINT(1) NULL,
    negativeEffects_isBodyFractured                  TINYINT(1) NULL,
    negativeEffects_isLegsFractured                  TINYINT(1) NULL,
    mutations_slot1                                  VARCHAR(255) NULL,
    mutations_slot2                                  VARCHAR(255) NULL,
    mutations_slot3                                  VARCHAR(255) NULL,
    mutations_slot4                                  VARCHAR(255) NULL,
    mutations_parentSlot1                            VARCHAR(255) NULL,
    mutations_parentSlot2                            VARCHAR(255) NULL,
    mutations_parentSlot3                            VARCHAR(255) NULL,
    mutations_parentSlot4                            VARCHAR(255) NULL,
    mutations_elderSlot1A                            VARCHAR(255) NULL,
    mutations_elderSlot2A                            VARCHAR(255) NULL,
    mutations_elderSlot3A                            VARCHAR(255) NULL,
    mutations_elderSlot4A                            VARCHAR(255) NULL,
    mutations_elderSlot1B                            VARCHAR(255) NULL,
    mutations_elderSlot2B                            VARCHAR(255) NULL,
    mutations_elderSlot3B                            VARCHAR(255) NULL,
    mutations_elderSlot4B                            VARCHAR(255) NULL,
    mutations_photosyntheticTissueStatAdder          DOUBLE NULL,
    mutations_photosynthesisStatAdder                DOUBLE NULL,
    mutations_nocturnalStatAdder                     DOUBLE NULL,
    mutations_featherweightTimeReducer               DOUBLE NULL,
    mutations_hydrodynamicSwimSpeedAdder             DOUBLE NULL,
    mutations_canPitOrgan                            DOUBLE NULL,
    mutations_waderMultiplier                        DOUBLE NULL,
    mutations_canDeciferHumanWriting                 TINYINT(1) NULL,
    mutationRequirements_unlockRequiredMutations     TEXT NULL,
    mutationRequirements_fractureMovementTime        DOUBLE NULL,
    mutationProlificReproductionChild                DOUBLE NULL,
    skinEffects_wetAmount                            DOUBLE NULL,
    skinEffects_duckweedAmount                       DOUBLE NULL,
    skinEffects_dryDuckweedAmount                    DOUBLE NULL,
    skinEffects_mudAmount                            DOUBLE NULL,
    skinEffects_dryMudAmount                         DOUBLE NULL,
    skinEffects_bloodAmount                          DOUBLE NULL,
    skinEffects_dryBloodAmount                       DOUBLE NULL,
    skinEffects_dirtAmount                           DOUBLE NULL,
    skinEffects_dustAmount                           DOUBLE NULL,
    skinEffects_vomitAmount                          DOUBLE NULL,
    wetDirection                                     DOUBLE NULL,
    isSheltered                                      TINYINT(1) NULL,
    canUseSpawnCode                                  TINYINT(1) NULL,
    spawnCodeTimesUsed                               DOUBLE NULL,
    elderReplicationStacksAmount                     DOUBLE NULL,
    eligiblePrime_cond1                              TINYINT(1) NULL,
    eligiblePrime_cond2                              TINYINT(1) NULL,
    eligiblePrime_cond3                              TINYINT(1) NULL,
    eligiblePrime_cond4                              TINYINT(1) NULL,
    eligiblePrime_cond5                              TINYINT(1) NULL,
    eligiblePrime_cond6                              TINYINT(1) NULL,
    eligiblePrime_cond7                              TINYINT(1) NULL,
    eligiblePrime_cond8                              TINYINT(1) NULL,
    eligiblePrime_cond9                              TINYINT(1) NULL,
    eligiblePrime_cond10                             TINYINT(1) NULL,
    eligiblePrime_isEligiblePrime                    TINYINT(1) NULL,
    eggs_egg0_exists                                 TINYINT(1) NULL,
    eggs_egg0_progress                               DOUBLE NULL,
    eggs_egg0_carb                                   DOUBLE NULL,
    eggs_egg0_lipid                                  DOUBLE NULL,
    eggs_egg0_protein                                DOUBLE NULL,
    eggs_egg1_exists                                 TINYINT(1) NULL,
    eggs_egg1_progress                               DOUBLE NULL,
    eggs_egg1_carb                                   DOUBLE NULL,
    eggs_egg1_lipid                                  DOUBLE NULL,
    eggs_egg1_protein                                DOUBLE NULL,
    eggs_egg2_exists                                 TINYINT(1) NULL,
    eggs_egg2_progress                               DOUBLE NULL,
    eggs_egg2_carb                                   DOUBLE NULL,
    eggs_egg2_lipid                                  DOUBLE NULL,
    eggs_egg2_protein                                DOUBLE NULL,
    eggs_egg3_exists                                 TINYINT(1) NULL,
    eggs_egg3_progress                               DOUBLE NULL,
    eggs_egg3_carb                                   DOUBLE NULL,
    eggs_egg3_lipid                                  DOUBLE NULL,
    eggs_egg3_protein                                DOUBLE NULL,
    howDied                                          VARCHAR(255) NULL,
    CONSTRAINT fk_live_dino_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- player_dino_snapshots = the files: one row per capture. Replaces
-- dino_snapshots\<base>_<state>\<epoch>.json PLUS dead_dinos\<base>.json /
-- stored_dinos\<base>.json (the flat "newest snapshot" summaries) — those
-- don't need their own table; "newest row for this base_name" is just
-- `ORDER BY captured_at_ms DESC LIMIT 1` against the index below (the life's
-- CURRENT state, from player_dino_lives, tells you whether that's a
-- dead/stored/active summary — the row itself doesn't need to say).
-- Caps (active-folder / shared-dead, both count AND byte-size) are a
-- raw-file-storage concern only, per the project owner's own earlier
-- instruction — NOT ported here; MySQL keeps full history uncapped.
CREATE TABLE IF NOT EXISTS player_dino_snapshots (
    id             BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64     CHAR(17)     NOT NULL,
    base_name      VARCHAR(160) NOT NULL,
    captured_at_ms BIGINT UNSIGNED NOT NULL, -- epoch ms, same value the file version's <epoch>.json name carries — BIGINT instead of DATETIME(3) specifically so ReadSnapshotJson(epochMs)/ListSnapshotTimestamps can round-trip exactly against caller-supplied epoch values with no float/timezone conversion risk
    snapshot_json  JSON         NOT NULL,
    KEY idx_dino_snap_player_base_ts (steam_id64, base_name, captured_at_ms),
    CONSTRAINT fk_dino_snapshots_life FOREIGN KEY (steam_id64, base_name)
        REFERENCES player_dino_lives(steam_id64, base_name) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces dead_dinos_meta.json + stored_dinos_meta.json — merged into one
-- table since a base_name only needs one meta row across its whole
-- lifetime (favorited only ever applies once dead, is_admin_gift only
-- once stored; a base_name never needs both files' worth of fields at
-- once). Sparse by nature, same as the two files were: no row at all for
-- a dino nobody has renamed/favorited/gifted.
CREATE TABLE IF NOT EXISTS player_dino_meta (
    steam_id64     CHAR(17)     NOT NULL,
    base_name      VARCHAR(160) NOT NULL,
    custom_name    VARCHAR(255) NOT NULL DEFAULT '',
    favorited      TINYINT(1)   NOT NULL DEFAULT 0,
    is_admin_gift  TINYINT(1)   NOT NULL DEFAULT 0,
    PRIMARY KEY (steam_id64, base_name),
    CONSTRAINT fk_dino_meta_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Alternate "wide" layout for
-- snapshot CAPTURES only (player_dino_lives is unaffected — the folder/
-- identity row stays the same regardless of this setting). Selected by
-- config.ini's snapshot_storage_mode = wide (default: blob, using
-- player_dino_snapshots above instead — see that table's own comment).
-- Mirrors how the VOIP backend is a single config value picking an
-- implementation, not separate schema files: run the CREATE TABLE below
-- (or don't) to match whichever mode config.ini is set to.
--
-- ONE ROW PER CAPTURE, one real COLUMN per field (173 of them) — this
-- replaces an earlier EAV design (one row per field) that was a
-- misunderstanding of what was actually wanted; corrected before that
-- design went anywhere beyond this one table and a small live test. Each
-- column is named exactly the same way the EAV version's field_name
-- values were: nested struct levels joined by "_" (e.g.
-- "customizer_maleDisplayColor_r", "eggs_egg0_exists",
-- "mutations_parentSlot2") — safe because every real field name in
-- DinoFullSnapshot's JSON form is camelCase with zero underscores of its
-- own (see mod_dino_restore.cpp's SerializeToJson). A true JSON ARRAY
-- (ancestors, bleedingDamages, bleedingTimers,
-- mutationRequirements_unlockRequiredMutations) is still ONE column
-- holding the whole value as compact JSON text — "all items in that one
-- field" still applies, it's just a column now instead of a row.
--
-- `dino_key` is `key` (DinoFullSnapshot's own key field) renamed only at
-- the SQL column level — `key` is a MySQL/MariaDB reserved word, a real
-- footgun as a bare column name (forgettable backtick-quoting everywhere
-- it's referenced); the JSON field itself is still named "key" in blob
-- mode and in the struct, this is purely a wide-table column identifier.
--
-- Column order below matches BuildSnapshotFieldSpecs()'s own emission
-- order in mod_dino_folders.cpp (identity/context, customizer, vitals/
-- location, nutrients, negative effects, mutations, skin effects, prime
-- eligibility, eggs, howDied last) purely for human readability when
-- browsing the table — MySQL doesn't care, and reordering columns later
-- is safe (an ALTER, not a semantic change).
CREATE TABLE IF NOT EXISTS player_dino_snapshot_fields (
    id             BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64     CHAR(17)     NOT NULL,
    base_name      VARCHAR(160) NOT NULL,
    captured_at_ms BIGINT UNSIGNED NOT NULL, -- same value player_dino_snapshots.captured_at_ms would hold for this capture
    capturedAtMs                                     DOUBLE NULL,
    captureReason                                    VARCHAR(255) NULL,
    steamId                                          VARCHAR(32) NULL,
    characterPtr                                     VARCHAR(32) NULL,
    dino_key                                         DOUBLE NULL,
    dino_id                                          DOUBLE NULL,
    mateId                                           DOUBLE NULL,
    mateName                                         VARCHAR(255) NULL,
    classPath                                        VARCHAR(512) NULL,
    ancestors                                        TEXT NULL,
    customizer_isFemale                              TINYINT(1) NULL,
    customizer_skinVariation                         DOUBLE NULL,
    customizer_patternIndex                          DOUBLE NULL,
    customizer_themeIndex                            DOUBLE NULL,
    customizer_maleDisplayColor_r                    DOUBLE NULL,
    customizer_maleDisplayColor_g                    DOUBLE NULL,
    customizer_maleDisplayColor_b                    DOUBLE NULL,
    customizer_maleDisplayColor_a                    DOUBLE NULL,
    customizer_markingsColor_r                       DOUBLE NULL,
    customizer_markingsColor_g                       DOUBLE NULL,
    customizer_markingsColor_b                       DOUBLE NULL,
    customizer_markingsColor_a                       DOUBLE NULL,
    customizer_bodyColor_r                           DOUBLE NULL,
    customizer_bodyColor_g                           DOUBLE NULL,
    customizer_bodyColor_b                           DOUBLE NULL,
    customizer_bodyColor_a                           DOUBLE NULL,
    customizer_flankColor_r                          DOUBLE NULL,
    customizer_flankColor_g                          DOUBLE NULL,
    customizer_flankColor_b                          DOUBLE NULL,
    customizer_flankColor_a                          DOUBLE NULL,
    customizer_underbellyColor_r                     DOUBLE NULL,
    customizer_underbellyColor_g                     DOUBLE NULL,
    customizer_underbellyColor_b                     DOUBLE NULL,
    customizer_underbellyColor_a                     DOUBLE NULL,
    customizer_teethColor_r                          DOUBLE NULL,
    customizer_teethColor_g                          DOUBLE NULL,
    customizer_teethColor_b                          DOUBLE NULL,
    customizer_teethColor_a                          DOUBLE NULL,
    customizer_mouthColor_r                          DOUBLE NULL,
    customizer_mouthColor_g                          DOUBLE NULL,
    customizer_mouthColor_b                          DOUBLE NULL,
    customizer_mouthColor_a                          DOUBLE NULL,
    customizer_clawsColor_r                          DOUBLE NULL,
    customizer_clawsColor_g                          DOUBLE NULL,
    customizer_clawsColor_b                          DOUBLE NULL,
    customizer_clawsColor_a                          DOUBLE NULL,
    customizer_detail1Color_r                        DOUBLE NULL,
    customizer_detail1Color_g                        DOUBLE NULL,
    customizer_detail1Color_b                        DOUBLE NULL,
    customizer_detail1Color_a                        DOUBLE NULL,
    customizer_eyesColor_r                           DOUBLE NULL,
    customizer_eyesColor_g                           DOUBLE NULL,
    customizer_eyesColor_b                           DOUBLE NULL,
    customizer_eyesColor_a                           DOUBLE NULL,
    customizer_skinCode                              VARCHAR(255) NULL,
    location_x                                       DOUBLE NULL,
    location_y                                       DOUBLE NULL,
    location_z                                       DOUBLE NULL,
    yaw                                              DOUBLE NULL,
    growth                                           DOUBLE NULL,
    health                                           DOUBLE NULL,
    stamina                                          DOUBLE NULL,
    hunger                                           DOUBLE NULL,
    thirst                                           DOUBLE NULL,
    oxygen                                           DOUBLE NULL,
    blood                                            DOUBLE NULL,
    lockedDamage                                     DOUBLE NULL,
    maxStamina                                       DOUBLE NULL,
    maxHunger                                        DOUBLE NULL,
    maxThirst                                        DOUBLE NULL,
    groupId                                          DOUBLE NULL,
    mouthGore                                        DOUBLE NULL,
    bleedingDamages                                  TEXT NULL,
    bleedingTimers                                   TEXT NULL,
    vomitDuration                                    DOUBLE NULL,
    nutrients_carbValue                              DOUBLE NULL,
    nutrients_proteinValue                           DOUBLE NULL,
    nutrients_lipidValue                             DOUBLE NULL,
    nutrients_lastNutrientEaten                      DOUBLE NULL,
    nutrients_malnutrition                           TINYINT(1) NULL,
    nutrients_bonesValue                             DOUBLE NULL,
    nutrients_cannibalValue                          DOUBLE NULL,
    nutrients_magyValue                              DOUBLE NULL,
    nutrients_rottenFleshValue                       DOUBLE NULL,
    nutrients_mushroomsValue                         DOUBLE NULL,
    headFracturedHealth                              DOUBLE NULL,
    bodyFracturedHealth                              DOUBLE NULL,
    legsFracturedHealth                              DOUBLE NULL,
    dietMeter                                        DOUBLE NULL,
    special1                                         DOUBLE NULL,
    hallucinationMeter                               DOUBLE NULL,
    negativeEffects_slovenly                         TINYINT(1) NULL,
    negativeEffects_fluidDeficient                   TINYINT(1) NULL,
    negativeEffects_hasCataracts                     TINYINT(1) NULL,
    negativeEffects_glassBones                       TINYINT(1) NULL,
    negativeEffects_isSickState                      TINYINT(1) NULL,
    negativeEffects_isHeadFractured                  TINYINT(1) NULL,
    negativeEffects_isBodyFractured                  TINYINT(1) NULL,
    negativeEffects_isLegsFractured                  TINYINT(1) NULL,
    mutations_slot1                                  VARCHAR(255) NULL,
    mutations_slot2                                  VARCHAR(255) NULL,
    mutations_slot3                                  VARCHAR(255) NULL,
    mutations_slot4                                  VARCHAR(255) NULL,
    mutations_parentSlot1                            VARCHAR(255) NULL,
    mutations_parentSlot2                            VARCHAR(255) NULL,
    mutations_parentSlot3                            VARCHAR(255) NULL,
    mutations_parentSlot4                            VARCHAR(255) NULL,
    mutations_elderSlot1A                            VARCHAR(255) NULL,
    mutations_elderSlot2A                            VARCHAR(255) NULL,
    mutations_elderSlot3A                            VARCHAR(255) NULL,
    mutations_elderSlot4A                            VARCHAR(255) NULL,
    mutations_elderSlot1B                            VARCHAR(255) NULL,
    mutations_elderSlot2B                            VARCHAR(255) NULL,
    mutations_elderSlot3B                            VARCHAR(255) NULL,
    mutations_elderSlot4B                            VARCHAR(255) NULL,
    mutations_photosyntheticTissueStatAdder          DOUBLE NULL,
    mutations_photosynthesisStatAdder                DOUBLE NULL,
    mutations_nocturnalStatAdder                     DOUBLE NULL,
    mutations_featherweightTimeReducer               DOUBLE NULL,
    mutations_hydrodynamicSwimSpeedAdder             DOUBLE NULL,
    mutations_canPitOrgan                            DOUBLE NULL,
    mutations_waderMultiplier                        DOUBLE NULL,
    mutations_canDeciferHumanWriting                 TINYINT(1) NULL,
    mutationRequirements_unlockRequiredMutations     TEXT NULL,
    mutationRequirements_fractureMovementTime        DOUBLE NULL,
    mutationProlificReproductionChild                DOUBLE NULL,
    skinEffects_wetAmount                            DOUBLE NULL,
    skinEffects_duckweedAmount                       DOUBLE NULL,
    skinEffects_dryDuckweedAmount                    DOUBLE NULL,
    skinEffects_mudAmount                            DOUBLE NULL,
    skinEffects_dryMudAmount                         DOUBLE NULL,
    skinEffects_bloodAmount                          DOUBLE NULL,
    skinEffects_dryBloodAmount                       DOUBLE NULL,
    skinEffects_dirtAmount                           DOUBLE NULL,
    skinEffects_dustAmount                           DOUBLE NULL,
    skinEffects_vomitAmount                          DOUBLE NULL,
    wetDirection                                     DOUBLE NULL,
    isSheltered                                      TINYINT(1) NULL,
    canUseSpawnCode                                  TINYINT(1) NULL,
    spawnCodeTimesUsed                               DOUBLE NULL,
    elderReplicationStacksAmount                     DOUBLE NULL,
    eligiblePrime_cond1                              TINYINT(1) NULL,
    eligiblePrime_cond2                              TINYINT(1) NULL,
    eligiblePrime_cond3                              TINYINT(1) NULL,
    eligiblePrime_cond4                              TINYINT(1) NULL,
    eligiblePrime_cond5                              TINYINT(1) NULL,
    eligiblePrime_cond6                              TINYINT(1) NULL,
    eligiblePrime_cond7                              TINYINT(1) NULL,
    eligiblePrime_cond8                              TINYINT(1) NULL,
    eligiblePrime_cond9                              TINYINT(1) NULL,
    eligiblePrime_cond10                             TINYINT(1) NULL,
    eligiblePrime_isEligiblePrime                    TINYINT(1) NULL,
    eggs_egg0_exists                                 TINYINT(1) NULL,
    eggs_egg0_progress                               DOUBLE NULL,
    eggs_egg0_carb                                   DOUBLE NULL,
    eggs_egg0_lipid                                  DOUBLE NULL,
    eggs_egg0_protein                                DOUBLE NULL,
    eggs_egg1_exists                                 TINYINT(1) NULL,
    eggs_egg1_progress                               DOUBLE NULL,
    eggs_egg1_carb                                   DOUBLE NULL,
    eggs_egg1_lipid                                  DOUBLE NULL,
    eggs_egg1_protein                                DOUBLE NULL,
    eggs_egg2_exists                                 TINYINT(1) NULL,
    eggs_egg2_progress                               DOUBLE NULL,
    eggs_egg2_carb                                   DOUBLE NULL,
    eggs_egg2_lipid                                  DOUBLE NULL,
    eggs_egg2_protein                                DOUBLE NULL,
    eggs_egg3_exists                                 TINYINT(1) NULL,
    eggs_egg3_progress                               DOUBLE NULL,
    eggs_egg3_carb                                   DOUBLE NULL,
    eggs_egg3_lipid                                  DOUBLE NULL,
    eggs_egg3_protein                                DOUBLE NULL,
    howDied                                          VARCHAR(255) NULL,
    UNIQUE KEY uq_dino_capture (steam_id64, base_name, captured_at_ms),
    CONSTRAINT fk_dino_wide_life FOREIGN KEY (steam_id64, base_name)
        REFERENCES player_dino_lives(steam_id64, base_name) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- EnforceActiveCap / EnforceDeadCapShared are explicit no-ops on the
-- MySQL path (see above) — favorited (player_dino_meta below) is still
-- recorded either way since it's meaningful metadata on its own, it just
-- doesn't drive any eviction while MySQL is the active store.

-- ── Skin catalog (server-wide, NOT per-player — admin-curated) ─────────
-- Three separate tables, one per source folder, deliberately NOT one
-- table with a folder/status column. mod_dino_skins.h's own comment
-- explains why the file version is three physical folders rather than a
-- status flag: "the shop only reads one folder" is enforced structurally,
-- not by every reader remembering to filter — a real bug (content-creator
-- skins showing "Owned — no longer available") came from collapsing that
-- distinction into a flag once already. Three tables preserves the same
-- guarantee: the shop query is `SELECT * FROM skin_presets`, full stop,
-- no WHERE clause anyone could forget.
-- colors_json (a 10-field SkinColors struct) was split into 40 real
-- columns, same "every JSON field is its own column" reason
-- as player_dino_snapshot_fields/player_live_dino above — these are
-- already one row per preset, so this is a straight blob->columns split,
-- no row-count question involved at all.
CREATE TABLE IF NOT EXISTS skin_presets (
    file_name     VARCHAR(255) NOT NULL PRIMARY KEY,
    name          VARCHAR(255) NOT NULL DEFAULT '',
    price         BIGINT       NOT NULL DEFAULT 0,
    status        VARCHAR(24)  NOT NULL DEFAULT '', -- '' | 'example'
    maleDisplayColor_r       DOUBLE NULL,
    maleDisplayColor_g       DOUBLE NULL,
    maleDisplayColor_b       DOUBLE NULL,
    maleDisplayColor_a       DOUBLE NULL,
    markingsColor_r          DOUBLE NULL,
    markingsColor_g          DOUBLE NULL,
    markingsColor_b          DOUBLE NULL,
    markingsColor_a          DOUBLE NULL,
    bodyColor_r              DOUBLE NULL,
    bodyColor_g              DOUBLE NULL,
    bodyColor_b              DOUBLE NULL,
    bodyColor_a              DOUBLE NULL,
    flankColor_r             DOUBLE NULL,
    flankColor_g             DOUBLE NULL,
    flankColor_b             DOUBLE NULL,
    flankColor_a             DOUBLE NULL,
    underbellyColor_r        DOUBLE NULL,
    underbellyColor_g        DOUBLE NULL,
    underbellyColor_b        DOUBLE NULL,
    underbellyColor_a        DOUBLE NULL,
    teethColor_r             DOUBLE NULL,
    teethColor_g             DOUBLE NULL,
    teethColor_b             DOUBLE NULL,
    teethColor_a             DOUBLE NULL,
    mouthColor_r             DOUBLE NULL,
    mouthColor_g             DOUBLE NULL,
    mouthColor_b             DOUBLE NULL,
    mouthColor_a             DOUBLE NULL,
    clawsColor_r             DOUBLE NULL,
    clawsColor_g             DOUBLE NULL,
    clawsColor_b             DOUBLE NULL,
    clawsColor_a             DOUBLE NULL,
    detail1Color_r           DOUBLE NULL,
    detail1Color_g           DOUBLE NULL,
    detail1Color_b           DOUBLE NULL,
    detail1Color_a           DOUBLE NULL,
    eyesColor_r              DOUBLE NULL,
    eyesColor_g              DOUBLE NULL,
    eyesColor_b              DOUBLE NULL,
    eyesColor_a              DOUBLE NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS skin_presets_legacy (
    file_name     VARCHAR(255) NOT NULL PRIMARY KEY,
    name          VARCHAR(255) NOT NULL DEFAULT '',
    price         BIGINT       NOT NULL DEFAULT 0,
    maleDisplayColor_r       DOUBLE NULL,
    maleDisplayColor_g       DOUBLE NULL,
    maleDisplayColor_b       DOUBLE NULL,
    maleDisplayColor_a       DOUBLE NULL,
    markingsColor_r          DOUBLE NULL,
    markingsColor_g          DOUBLE NULL,
    markingsColor_b          DOUBLE NULL,
    markingsColor_a          DOUBLE NULL,
    bodyColor_r              DOUBLE NULL,
    bodyColor_g              DOUBLE NULL,
    bodyColor_b              DOUBLE NULL,
    bodyColor_a              DOUBLE NULL,
    flankColor_r             DOUBLE NULL,
    flankColor_g             DOUBLE NULL,
    flankColor_b             DOUBLE NULL,
    flankColor_a             DOUBLE NULL,
    underbellyColor_r        DOUBLE NULL,
    underbellyColor_g        DOUBLE NULL,
    underbellyColor_b        DOUBLE NULL,
    underbellyColor_a        DOUBLE NULL,
    teethColor_r             DOUBLE NULL,
    teethColor_g             DOUBLE NULL,
    teethColor_b             DOUBLE NULL,
    teethColor_a             DOUBLE NULL,
    mouthColor_r             DOUBLE NULL,
    mouthColor_g             DOUBLE NULL,
    mouthColor_b             DOUBLE NULL,
    mouthColor_a             DOUBLE NULL,
    clawsColor_r             DOUBLE NULL,
    clawsColor_g             DOUBLE NULL,
    clawsColor_b             DOUBLE NULL,
    clawsColor_a             DOUBLE NULL,
    detail1Color_r           DOUBLE NULL,
    detail1Color_g           DOUBLE NULL,
    detail1Color_b           DOUBLE NULL,
    detail1Color_a           DOUBLE NULL,
    eyesColor_r              DOUBLE NULL,
    eyesColor_g              DOUBLE NULL,
    eyesColor_b              DOUBLE NULL,
    eyesColor_a              DOUBLE NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS content_creators_skins (
    file_name     VARCHAR(255) NOT NULL PRIMARY KEY,
    name          VARCHAR(255) NOT NULL DEFAULT '',
    maleDisplayColor_r       DOUBLE NULL,
    maleDisplayColor_g       DOUBLE NULL,
    maleDisplayColor_b       DOUBLE NULL,
    maleDisplayColor_a       DOUBLE NULL,
    markingsColor_r          DOUBLE NULL,
    markingsColor_g          DOUBLE NULL,
    markingsColor_b          DOUBLE NULL,
    markingsColor_a          DOUBLE NULL,
    bodyColor_r              DOUBLE NULL,
    bodyColor_g              DOUBLE NULL,
    bodyColor_b              DOUBLE NULL,
    bodyColor_a              DOUBLE NULL,
    flankColor_r             DOUBLE NULL,
    flankColor_g             DOUBLE NULL,
    flankColor_b             DOUBLE NULL,
    flankColor_a             DOUBLE NULL,
    underbellyColor_r        DOUBLE NULL,
    underbellyColor_g        DOUBLE NULL,
    underbellyColor_b        DOUBLE NULL,
    underbellyColor_a        DOUBLE NULL,
    teethColor_r             DOUBLE NULL,
    teethColor_g             DOUBLE NULL,
    teethColor_b             DOUBLE NULL,
    teethColor_a             DOUBLE NULL,
    mouthColor_r             DOUBLE NULL,
    mouthColor_g             DOUBLE NULL,
    mouthColor_b             DOUBLE NULL,
    mouthColor_a             DOUBLE NULL,
    clawsColor_r             DOUBLE NULL,
    clawsColor_g             DOUBLE NULL,
    clawsColor_b             DOUBLE NULL,
    clawsColor_a             DOUBLE NULL,
    detail1Color_r           DOUBLE NULL,
    detail1Color_g           DOUBLE NULL,
    detail1Color_b           DOUBLE NULL,
    detail1Color_a           DOUBLE NULL,
    eyesColor_r              DOUBLE NULL,
    eyesColor_g              DOUBLE NULL,
    eyesColor_b              DOUBLE NULL,
    eyesColor_a              DOUBLE NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Generic one-shot seed tracking —
-- DB equivalent of a sentinel file like affiliates\_affiliates_seeded.marker
-- (AffiliateRegistry::SeededMarkerPath, mod_companion_affiliates.h).
-- Deliberately generic/reusable across every registry that needs this
-- "seed once, ever, regardless of whether the seeded content still exists"
-- pattern (affiliates now, skin catalog folders next) rather than a
-- bespoke boolean column per table — the whole point of a marker row is
-- that it's independent of the data it gates, same as the file version.
CREATE TABLE IF NOT EXISTS seed_markers (
    marker_name  VARCHAR(64) NOT NULL PRIMARY KEY,
    seeded_at    DATETIME(3) NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ── Affiliates (server-wide, NOT per-player — admin-curated) ───────────
-- Replaces one .ini file per creator under data\affiliates\.
CREATE TABLE IF NOT EXISTS affiliates (
    file_name               VARCHAR(255) NOT NULL PRIMARY KEY,
    name                     VARCHAR(255) NOT NULL DEFAULT '',
    link                     VARCHAR(512) NOT NULL DEFAULT '',
    platform                 VARCHAR(32)  NOT NULL DEFAULT '',
    content_type             VARCHAR(32)  NOT NULL DEFAULT '',
    skin_name                VARCHAR(255) NOT NULL DEFAULT '',
    -- The 40 columns below (split from a skin_colors_json blob,
    -- same reasoning as skin_presets' own colors_json split just above)
    -- are only meaningful when skin_name is set.
    maleDisplayColor_r       DOUBLE NULL,
    maleDisplayColor_g       DOUBLE NULL,
    maleDisplayColor_b       DOUBLE NULL,
    maleDisplayColor_a       DOUBLE NULL,
    markingsColor_r          DOUBLE NULL,
    markingsColor_g          DOUBLE NULL,
    markingsColor_b          DOUBLE NULL,
    markingsColor_a          DOUBLE NULL,
    bodyColor_r              DOUBLE NULL,
    bodyColor_g              DOUBLE NULL,
    bodyColor_b              DOUBLE NULL,
    bodyColor_a              DOUBLE NULL,
    flankColor_r             DOUBLE NULL,
    flankColor_g             DOUBLE NULL,
    flankColor_b             DOUBLE NULL,
    flankColor_a             DOUBLE NULL,
    underbellyColor_r        DOUBLE NULL,
    underbellyColor_g        DOUBLE NULL,
    underbellyColor_b        DOUBLE NULL,
    underbellyColor_a        DOUBLE NULL,
    teethColor_r             DOUBLE NULL,
    teethColor_g             DOUBLE NULL,
    teethColor_b             DOUBLE NULL,
    teethColor_a             DOUBLE NULL,
    mouthColor_r             DOUBLE NULL,
    mouthColor_g             DOUBLE NULL,
    mouthColor_b             DOUBLE NULL,
    mouthColor_a             DOUBLE NULL,
    clawsColor_r             DOUBLE NULL,
    clawsColor_g             DOUBLE NULL,
    clawsColor_b             DOUBLE NULL,
    clawsColor_a             DOUBLE NULL,
    detail1Color_r           DOUBLE NULL,
    detail1Color_g           DOUBLE NULL,
    detail1Color_b           DOUBLE NULL,
    detail1Color_a           DOUBLE NULL,
    eyesColor_r              DOUBLE NULL,
    eyesColor_g              DOUBLE NULL,
    eyesColor_b              DOUBLE NULL,
    eyesColor_a              DOUBLE NULL,
    steam_id64               CHAR(17)     NOT NULL DEFAULT '',
    status                   VARCHAR(24)  NOT NULL DEFAULT 'affiliate',
    points_per_hour          DOUBLE       NOT NULL DEFAULT 0,
    points_multiplier        DOUBLE       NOT NULL DEFAULT 1,
    skin_unlock_watch_hours  DOUBLE       NOT NULL DEFAULT 0
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ── data\misc\ ───────────────────────────────────────────────────────────
-- mumble_links.json is deliberately NOT given a table here — confirmed
-- to be a not-yet-built feature (the macro/path exist,
-- nothing reads or writes through them yet), not a migration target.
-- Revisit when that feature is actually designed.

-- Replaces data\misc\party_codes.json ({steamId: code} flat map).
CREATE TABLE IF NOT EXISTS player_party_codes (
    steam_id64  CHAR(17)    NOT NULL PRIMARY KEY,
    code        VARCHAR(64) NOT NULL,
    CONSTRAINT fk_party_codes_player FOREIGN KEY (steam_id64)
        REFERENCES players(steam_id64)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Replaces data\misc\bans.ndjson. One row per ban — kept rather than a
-- single steam_id64-keyed row, as a free audit trail for players
-- banned/removed/re-banned without an explicit unban between, BUT
-- RemoveBan still deletes every row for that steam_id64 (matching the
-- in-memory map's own `m_bans.erase(it)` — a real erasure, not an
-- expiry flag), so this isn't a permanent history in the way
-- player_dino_snapshots is; it only survives between an AddBan and the
-- next RemoveBan for the same player. ListBans()/IsBanned() both query
-- "the single newest row per steam_id64" (see mod_companion_bans.cpp's
-- own DB query comments) so they return the same one-entry-per-banned-
-- player shape the in-memory map always has, even though more than one
-- row can exist underneath.
--
-- banned_at_ticks/expires_at_ticks are BIGINT, not DATETIME — bannedAtMs/
-- expiresAtMs are GetTickCount64() values (ms since THIS PROCESS booted),
-- not wall-clock epoch times, confirmed from BanRegistry::AddBan's own
-- comment ("not a wall-clock timestamp"). That's a pre-existing quirk of
-- the file format (bans.ndjson stores these exact raw numbers too) that
-- already means a temp ban's remaining time is NOT meaningful across a
-- server restart — replicated here as-is rather than "fixed" into real
-- timestamps, which would silently change behavior between file and
-- MySQL modes. expires_at_ticks = 0 is permanent, same as the in-memory
-- struct's own convention.
CREATE TABLE IF NOT EXISTS bans (
    id                 BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    steam_id64         CHAR(17)     NOT NULL,
    reason             TEXT         NULL,
    banned_at_ticks    BIGINT UNSIGNED NOT NULL,
    expires_at_ticks   BIGINT UNSIGNED NOT NULL DEFAULT 0, -- 0 = permanent
    banned_by_name     VARCHAR(255) NOT NULL DEFAULT '',
    banned_by_steamid  CHAR(17)     NOT NULL DEFAULT '',
    KEY idx_bans_steamid_ticks (steam_id64, banned_at_ticks)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
