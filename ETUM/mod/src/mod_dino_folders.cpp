// ============================================================
// PURPOSE: mod_dino_folders.h implementation. See that file's AI notes
//          for the full layout/eviction/displacement-rule reasoning.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <mutex>
#include <random>   // MakeSnapshotKey's nonce
#include <unordered_map>
#include <algorithm>
#include <chrono>   // local epoch-ms-now, see WallClockEpochMsLocal below
#include <cstdlib>  // strtoull — parsing numeric columns back out of ResultSet's std::string fields
#include <cstdio>   // snprintf — ReserializeJsonValue's number formatting (wide mode's 4 array-type columns)
#include <cmath>    // std::floor/std::abs — wide-mode integral-number detection
#include <ctime>

#include "mod_dino_folders.h"
#include "mod_custom_prime.h"
#include "mod_companion_config.h"
#include "mod_companion_json.h"
#include "mod_json_value.h"        // ETUM::json::JsonValue/Parse — nested-JSON tree parser, for dead_dinos_meta.json (an array of objects; mod_companion_json.h's own "json" alias below is the FLAT wire-protocol parser and can't read this)
#include "mod_dino_restore.h"      // DinoFullSnapshot/ParseJsonToSnapshot — ListMyDeadDinos parses each dead_dinos\<base>.json to get classPath/capturedAtMs; no include cycle (mod_dino_restore.h doesn't include this header)
#include "mod_player_store.h"      // ETUM::g_playerStore — DinoStorageSlotsCache's warm-start/persist calls
#include "mod_logger.h"
#include "mod_mysql_client.h"      // ETUM::mysql::Connection/PreparedStatement — see useMysql() below
#include "mod_features.h"          // ETUM::features::g_features.IsEnabled(FeatureId::MySQLMirroring)
#include "mod_config.h"            // InjConfig g_cfg — mysqlHost/Port/User/Password/Database, same fields mod_player_store.cpp already reads

namespace fs = std::filesystem;

// [Standing convention] g_cfg has no header-level extern — every .cpp using
// it declares its own, same as mod_player_store.cpp/mod_companion_server.cpp.
namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::dino_folders {

// ETUM::companion::json is a SIBLING namespace, not reachable via
// unqualified lookup from ETUM::dino_folders — same situation as
// mod_dino_restore.cpp's own alias, see that file's comment for why.
namespace json = ETUM::companion::json;

namespace {

struct ActiveDinoState {
    std::wstring baseName;
    uintptr_t    characterPtr = 0;

    // [Identity change detection] A pointer alone cannot tell one life from
    // the next: a pawn freed on death can be handed straight back to the
    // respawn, so the same address legitimately becomes a DIFFERENT dino
    // with no pointer change to notice. These two are what make that case
    // visible — a Rex becoming a Galli, or 50% growth becoming 25%, is not
    // something that happens to one animal.
    std::wstring species;
    double       growth = -1.0;   // -1 = not yet known
};

// How far growth may fall on the same pointer before it is treated as a new
// life rather than the same dino.
//
// Growth only ever rises within a life. Any fall is either a respawn or a
// bad read, and both are better handled as "this is a different dino" than
// as a silent continuation — the failure mode of guessing wrong the other
// way is a dead dino sitting in the active folder forever, which is the
// bug being fixed. The threshold is generous so float noise and a stale
// mid-capture read can't trip it; a real respawn is a far larger drop.
// (the value is companion.ini [dino_storage] identity_growth_drop_threshold)
std::mutex                                        s_activeMtx;
std::unordered_map<std::wstring, ActiveDinoState> s_active;

// See MarkPendingRestore's header comment for the full
// bug this exists to fix: an admin restore's real new characterPtr isn't
// known at the moment the folder gets renamed to "_active" on disk
// (AddSpawnRequest is very likely deferred to a later tick — see
// mod_dino_apply.h), so s_active can't be updated with the correct
// pointer yet. Recording baseName here instead and having
// GetOrCreateActiveDinoFolder consume it on the FIRST real poll after the
// restore avoids ever writing a stale/soon-to-be-destroyed characterPtr
// into s_active, which would otherwise make that very next poll look like
// a brand new life and spawn a redundant "_active" folder next to the one
// the restore just created.
//
// UPDATE (real bug found in a player test — self-service Load/Store):
// this marker used to be trusted UNCONDITIONALLY by whatever poll consumed
// it, however much later that happened, for whatever character it
// happened to observe. If the restored dino's own real first poll never
// fires (it dies again almost immediately, or the AddSpawnRequest call
// silently didn't take), the marker just sits here — and the NEXT
// completely unrelated life (even a different species) gets wrongly
// mapped onto the restored dino's OLD folder the moment any poll fires for
// this player again. Observed directly: a player who loaded a Ceratosaurus,
// then was later confirmed playing a Herrerasaurus, still got
// "resuming folder Ceratosaurus_..." in the log. Now carries a
// set-at-tick timestamp and is validated against the actually-observed
// species before being trusted — see GetOrCreateActiveDinoFolder's own
// consumption logic below for both checks.
struct PendingRestoreEntry { std::wstring baseName; ULONGLONG setAtTickMs; };
std::unordered_map<std::wstring, PendingRestoreEntry> s_pendingRestore; // steamId64 -> {baseName, setAtTickMs}, same mutex as s_active
constexpr ULONGLONG kMaxPendingRestoreAgeMs = 5ull * 60 * 1000; // 5 minutes — generous; a real poll should observe the restored dino's real spawn within seconds under normal conditions

std::wstring PlayerRoot(const std::wstring& steamId64)      { return ETUM::companion::g_companionCfg.playersDir + L"\\" + steamId64; }
std::wstring SnapshotsRoot(const std::wstring& steamId64)   { return PlayerRoot(steamId64) + L"\\dino_snapshots"; }
std::wstring DeadLookupRoot(const std::wstring& steamId64)  { return PlayerRoot(steamId64) + L"\\dead_dinos"; }
std::wstring StoredLookupRoot(const std::wstring& steamId64){ return PlayerRoot(steamId64) + L"\\stored_dinos"; }
std::wstring DeadDinoMetaPath(const std::wstring& steamId64){ return PlayerRoot(steamId64) + L"\\dead_dinos_meta.json"; }
std::wstring StoredDinoMetaPath(const std::wstring& steamId64){ return PlayerRoot(steamId64) + L"\\stored_dinos_meta.json"; }

fs::path FolderPath(const std::wstring& steamId64, const std::wstring& baseName, const wchar_t* suffix)
{
    return fs::path(SnapshotsRoot(steamId64)) / (baseName + L"_" + suffix);
}

// Windows-filename-safe timestamp, e.g. "2026-08-04_14-32-05". Wall-clock,
// not GetTickCount64 — these folder names are meant for a human to browse.
std::wstring FormatSpawnDate(uint64_t wallClockMs)
{
    time_t secs = (time_t)(wallClockMs / 1000);
    tm t{};
    localtime_s(&t, &secs);
    wchar_t buf[32];
    swprintf_s(buf, L"%04d-%02d-%02d_%02d-%02d-%02d",
        t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    return buf;
}

std::wstring ToWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// Naive per-character narrowing — same convention this project already
// uses everywhere else for steamId/baseName-shaped strings (e.g.
// mod_companion_server.cpp's own steamNarrow construction). ASCII-only;
// a dino renamed with non-ASCII characters will get mangled on the
// round-trip, same known limitation as everywhere else this pattern is
// used in this codebase — not a new gap introduced here.
std::string ToNarrow(const std::wstring& s)
{
    std::string out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back(static_cast<char>(c & 0x7F));
    return out;
}

// ── MySQL ────────────────────────────
// Same "replace, not mirror" contract and useMysql() gate convention as
// mod_player_store.cpp — this module owns its own
// Connection rather than sharing PlayerStore's, same "each store is
// self-contained" pattern PlayerStore itself already establishes (it
// doesn't share a connection with anything else either). Caps
// (EnforceActiveCap/EnforceDeadCapShared) are raw-file-storage-only per
// the project's own instruction — see their no-op branches below — so
// there is no eviction logic to port here, only create/transition/read.
ETUM::mysql::Connection s_mysql;
std::once_flag         s_mysqlConnectOnce;

void EnsureMysqlStarted()
{
    std::call_once(s_mysqlConnectOnce, [] {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host     = ETUM::g_cfg.mysqlHost;
        cfg.port     = ETUM::g_cfg.mysqlPort;
        cfg.user     = ETUM::g_cfg.mysqlUser;
        cfg.password = ETUM::g_cfg.mysqlPassword;
        cfg.database = ETUM::g_cfg.mysqlDatabase;
        if (!s_mysql.Connect(cfg)) {
            LOG_WARN("[DinoFolders] mysql_mirroring is on but the initial MySQL connect failed — "
                "will keep retrying on each call until it comes up. No dino-snapshot data is "
                "written anywhere while it's down (replace, not mirror — same as PlayerStore).");
        }
    });
}

// Single gate every DB branch below checks — same shape as
// PlayerStore::useMysql(): feature on AND connection confirmed live right
// now (EnsurePing() may trigger a reconnect attempt).
bool useMysql()
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    EnsureMysqlStarted();
    return s_mysql.EnsurePing();
}

// Mirrors PlayerStore::dbEnsurePlayerRow — every child table here FKs to
// `players`, so this must succeed (or already be a no-op) before any
// dino-life write. Near-free once the row exists (the common case).
bool dbEnsurePlayerRow(const std::wstring& steamId64)
{
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("INSERT INTO players (steam_id64) VALUES (?) "
                     "ON DUPLICATE KEY UPDATE steam_id64 = steam_id64"))
    {
        LOG_WARN("[DinoFolders] dbEnsurePlayerRow prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbEnsurePlayerRow execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// Creates the "folder" row — player_dino_lives — for a brand-new life.
// state defaults to 'active' (the only state anything mints a life
// directly into — see every other call site) except
// CreateStoredDinoFromSnapshot, which mints straight into 'stored' since
// an admin-authored dino was never alive to begin with (see that
// function's own comment).
bool dbInsertLife(const std::wstring& steamId64, const std::wstring& baseName, const std::wstring& snapshotKey,
    const char* state = "active")
{
    if (!dbEnsurePlayerRow(steamId64)) return false;
    ETUM::mysql::PreparedStatement st(s_mysql);
    std::string sql = "INSERT INTO player_dino_lives (steam_id64, base_name, state, snapshot_key, created_at) "
                       "VALUES (?, ?, '" + std::string(state) + "', ?, NOW(3))";
    if (!st.Prepare(sql)) {
        LOG_WARN("[DinoFolders] dbInsertLife prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindString(ToNarrow(snapshotKey));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbInsertLife execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// ── player_dino_meta helpers (used by the Set*/Mark* functions below) ──
struct MetaRow { bool found = false; std::wstring customName; bool favorited = false; bool isAdminGift = false; };

MetaRow dbGetMetaRow(const std::wstring& steamId64, const std::wstring& baseName)
{
    std::string sql = "SELECT custom_name, favorited, is_admin_gift FROM player_dino_meta "
        "WHERE steam_id64 = '" + s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" +
        s_mysql.Escape(ToNarrow(baseName)) + "'";
    ETUM::mysql::ResultSet rs;
    MetaRow out;
    if (!s_mysql.Query(sql, &rs) || rs.empty()) return out;
    out.found = true;
    auto cn = rs.firstRow("custom_name");
    auto fav = rs.firstRow("favorited");
    auto gift = rs.firstRow("is_admin_gift");
    if (cn.has_value()) out.customName = ToWide(*cn);
    if (fav.has_value()) out.favorited = (*fav != "0");
    if (gift.has_value()) out.isAdminGift = (*gift != "0");
    return out;
}

// Each of the three upserts below only sets the ONE column it owns —
// ON DUPLICATE KEY UPDATE on a subset of columns leaves the rest of an
// existing row untouched, same "only this one field changes" contract the
// file version's `meta[baseName].customName = x; Save(...)` has (it also
// only ever touches one field per call, just via a full map round-trip
// instead of a targeted column update).
bool dbUpsertMetaCustomName(const std::wstring& steamId64, const std::wstring& baseName, const std::wstring& customName)
{
    if (!dbEnsurePlayerRow(steamId64)) return false;
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("INSERT INTO player_dino_meta (steam_id64, base_name, custom_name) VALUES (?, ?, ?) "
                     "ON DUPLICATE KEY UPDATE custom_name = VALUES(custom_name)"))
    {
        LOG_WARN("[DinoFolders] dbUpsertMetaCustomName prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindString(ToNarrow(customName));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbUpsertMetaCustomName execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool dbUpsertMetaFavorite(const std::wstring& steamId64, const std::wstring& baseName, bool favorited)
{
    if (!dbEnsurePlayerRow(steamId64)) return false;
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("INSERT INTO player_dino_meta (steam_id64, base_name, favorited) VALUES (?, ?, ?) "
                     "ON DUPLICATE KEY UPDATE favorited = VALUES(favorited)"))
    {
        LOG_WARN("[DinoFolders] dbUpsertMetaFavorite prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindBool(favorited);
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbUpsertMetaFavorite execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool dbUpsertMetaAdminGift(const std::wstring& steamId64, const std::wstring& baseName)
{
    if (!dbEnsurePlayerRow(steamId64)) return false;
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("INSERT INTO player_dino_meta (steam_id64, base_name, is_admin_gift) VALUES (?, ?, 1) "
                     "ON DUPLICATE KEY UPDATE is_admin_gift = 1"))
    {
        LOG_WARN("[DinoFolders] dbUpsertMetaAdminGift prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbUpsertMetaAdminGift execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// For SetDeadDinoFavorite's cap check — mirrors the file path's own
// "walk every entry, count favorited" loop, just as a COUNT(*) instead.
size_t dbCountFavoritedDead(const std::wstring& steamId64)
{
    std::string sql = "SELECT COUNT(*) AS cnt FROM player_dino_meta WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND favorited = 1";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return 0;
    auto v = rs.firstRow("cnt");
    return v.has_value() ? (size_t)std::strtoull(v->c_str(), nullptr, 10) : 0;
}

// Single-row state transition — see the schema comment on player_dino_lives
// for why this replaces a folder rename so directly. fromState is checked
// so a stale/racing caller can't stomp a transition that already happened
// (same defensive spirit as the file path's rename-then-check-error).
bool dbUpdateLifeState(const std::wstring& steamId64, const std::wstring& baseName,
    const char* fromState, const char* toState)
{
    ETUM::mysql::PreparedStatement st(s_mysql);
    std::string sql = "UPDATE player_dino_lives SET state = ? WHERE steam_id64 = ? AND base_name = ? AND state = ?";
    if (!st.Prepare(sql)) {
        LOG_WARN("[DinoFolders] dbUpdateLifeState prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(toState);
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindString(fromState);
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbUpdateLifeState execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return st.AffectedRows() > 0;
}

// ── Wide-mode snapshot fields ────────────────────────
// Selected by config.ini's snapshot_storage_mode — see InjConfig's own
// comment on that field. "wide" explodes a capture into one row per field
// in player_dino_snapshot_fields instead of one JSON column, per the
// project owner's own explicit instruction and tradeoff — see schema.sql's own
// comment on that table for the full reasoning.
//
// Every field this project's own SerializeToJson (mod_dino_restore.cpp)
// emits gets EXACTLY one entry here, in the exact same order, so
// field_order (the array index below) reads top-to-bottom the same way
// that function's own output does — identity/context, customizer,
// vitals/location, nutrients, negative effects, mutations, skin effects,
// prime eligibility, eggs, howDied last. A nested struct's name is merged
// into the field name with "_" (e.g. "customizer_maleDisplayColor_r"),
// exactly the convention as requested; the four true JSON ARRAY
// fields (ancestors, bleedingDamages, bleedingTimers,
// mutationRequirements_unlockRequiredMutations) each still get exactly
// ONE entry — "all items in that one field," per the project's own
// instruction — with their whole value stored as a compact JSON array
// string rather than exploded further (no fixed field name to key
// per-element rows by for a variable-length list).
enum class SnapshotFieldKind : uint8_t { Number, Bool, String, Array };

struct SnapshotFieldSpec {
    std::string name;
    std::string seg1, seg2, seg3; // empty = unused — walked via WalkFieldPath below
    SnapshotFieldKind kind;
    // The actual SQL column name in
    // player_dino_snapshot_fields/player_live_dino — identical to `name`
    // for every field except "key", which collides with a MySQL/MariaDB
    // reserved word (see schema.sql's own comment on dino_key). Keeping
    // this as a separate field rather than special-casing "key" at every
    // call site that builds SQL.
    std::string sqlColumn;
};

std::vector<SnapshotFieldSpec> BuildSnapshotFieldSpecs()
{
    std::vector<SnapshotFieldSpec> f;
    auto add = [&](const char* name, const char* s1, const char* s2, const char* s3, SnapshotFieldKind k) {
        f.push_back({ name, s1, s2 ? s2 : "", s3 ? s3 : "", k });
    };

    add("capturedAtMs", "capturedAtMs", nullptr, nullptr, SnapshotFieldKind::Number);
    add("captureReason", "captureReason", nullptr, nullptr, SnapshotFieldKind::String);
    add("steamId", "steamId", nullptr, nullptr, SnapshotFieldKind::String);
    add("characterPtr", "characterPtr", nullptr, nullptr, SnapshotFieldKind::String); // serialized as a hex string, see SerializeToJson
    add("key", "key", nullptr, nullptr, SnapshotFieldKind::Number);
    add("id", "id", nullptr, nullptr, SnapshotFieldKind::Number);
    add("mateId", "mateId", nullptr, nullptr, SnapshotFieldKind::Number);
    add("mateName", "mateName", nullptr, nullptr, SnapshotFieldKind::String);
    add("classPath", "classPath", nullptr, nullptr, SnapshotFieldKind::String);
    add("ancestors", "ancestors", nullptr, nullptr, SnapshotFieldKind::Array);

    add("customizer_isFemale", "customizer", "isFemale", nullptr, SnapshotFieldKind::Bool);
    add("customizer_skinVariation", "customizer", "skinVariation", nullptr, SnapshotFieldKind::Number);
    add("customizer_patternIndex", "customizer", "patternIndex", nullptr, SnapshotFieldKind::Number);
    add("customizer_themeIndex", "customizer", "themeIndex", nullptr, SnapshotFieldKind::Number);
    {
        static const char* kColorNames[] = {
            "maleDisplayColor","markingsColor","bodyColor","flankColor","underbellyColor",
            "teethColor","mouthColor","clawsColor","detail1Color","eyesColor"
        };
        static const char* kChannels[] = { "r","g","b","a" };
        for (const char* cn : kColorNames)
            for (const char* ch : kChannels)
                f.push_back({ std::string("customizer_") + cn + "_" + ch, "customizer", cn, ch, SnapshotFieldKind::Number });
    }
    add("customizer_skinCode", "customizer", "skinCode", nullptr, SnapshotFieldKind::String);

    add("location_x", "location", "x", nullptr, SnapshotFieldKind::Number);
    add("location_y", "location", "y", nullptr, SnapshotFieldKind::Number);
    add("location_z", "location", "z", nullptr, SnapshotFieldKind::Number);

    add("yaw", "yaw", nullptr, nullptr, SnapshotFieldKind::Number);
    add("growth", "growth", nullptr, nullptr, SnapshotFieldKind::Number);
    add("health", "health", nullptr, nullptr, SnapshotFieldKind::Number);
    add("stamina", "stamina", nullptr, nullptr, SnapshotFieldKind::Number);
    add("hunger", "hunger", nullptr, nullptr, SnapshotFieldKind::Number);
    add("thirst", "thirst", nullptr, nullptr, SnapshotFieldKind::Number);
    add("oxygen", "oxygen", nullptr, nullptr, SnapshotFieldKind::Number);
    add("blood", "blood", nullptr, nullptr, SnapshotFieldKind::Number);
    add("lockedDamage", "lockedDamage", nullptr, nullptr, SnapshotFieldKind::Number);
    add("maxStamina", "maxStamina", nullptr, nullptr, SnapshotFieldKind::Number);
    add("maxHunger", "maxHunger", nullptr, nullptr, SnapshotFieldKind::Number);
    add("maxThirst", "maxThirst", nullptr, nullptr, SnapshotFieldKind::Number);
    add("groupId", "groupId", nullptr, nullptr, SnapshotFieldKind::Number);
    add("mouthGore", "mouthGore", nullptr, nullptr, SnapshotFieldKind::Number);
    add("bleedingDamages", "bleedingDamages", nullptr, nullptr, SnapshotFieldKind::Array);
    add("bleedingTimers", "bleedingTimers", nullptr, nullptr, SnapshotFieldKind::Array);
    add("vomitDuration", "vomitDuration", nullptr, nullptr, SnapshotFieldKind::Number);

    add("nutrients_carbValue", "nutrients", "carbValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_proteinValue", "nutrients", "proteinValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_lipidValue", "nutrients", "lipidValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_lastNutrientEaten", "nutrients", "lastNutrientEaten", nullptr, SnapshotFieldKind::Number);
    add("nutrients_malnutrition", "nutrients", "malnutrition", nullptr, SnapshotFieldKind::Bool);
    add("nutrients_bonesValue", "nutrients", "bonesValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_cannibalValue", "nutrients", "cannibalValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_magyValue", "nutrients", "magyValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_rottenFleshValue", "nutrients", "rottenFleshValue", nullptr, SnapshotFieldKind::Number);
    add("nutrients_mushroomsValue", "nutrients", "mushroomsValue", nullptr, SnapshotFieldKind::Number);

    add("headFracturedHealth", "headFracturedHealth", nullptr, nullptr, SnapshotFieldKind::Number);
    add("bodyFracturedHealth", "bodyFracturedHealth", nullptr, nullptr, SnapshotFieldKind::Number);
    add("legsFracturedHealth", "legsFracturedHealth", nullptr, nullptr, SnapshotFieldKind::Number);
    add("dietMeter", "dietMeter", nullptr, nullptr, SnapshotFieldKind::Number);
    add("special1", "special1", nullptr, nullptr, SnapshotFieldKind::Number);
    add("hallucinationMeter", "hallucinationMeter", nullptr, nullptr, SnapshotFieldKind::Number);

    {
        static const char* kNegEffects[] = {
            "slovenly","fluidDeficient","hasCataracts","glassBones",
            "isSickState","isHeadFractured","isBodyFractured","isLegsFractured"
        };
        for (const char* k : kNegEffects) f.push_back({ std::string("negativeEffects_") + k, "negativeEffects", k, "", SnapshotFieldKind::Bool });
    }

    {
        static const char* kMutationStringSlots[] = {
            "slot1","slot2","slot3","slot4",
            "parentSlot1","parentSlot2","parentSlot3","parentSlot4",
            "elderSlot1A","elderSlot2A","elderSlot3A","elderSlot4A",
            "elderSlot1B","elderSlot2B","elderSlot3B","elderSlot4B"
        };
        for (const char* k : kMutationStringSlots) f.push_back({ std::string("mutations_") + k, "mutations", k, "", SnapshotFieldKind::String });
        static const char* kMutationNumberFields[] = {
            "photosyntheticTissueStatAdder","photosynthesisStatAdder","nocturnalStatAdder",
            "featherweightTimeReducer","hydrodynamicSwimSpeedAdder","canPitOrgan","waderMultiplier"
        };
        for (const char* k : kMutationNumberFields) f.push_back({ std::string("mutations_") + k, "mutations", k, "", SnapshotFieldKind::Number });
    }
    add("mutations_canDeciferHumanWriting", "mutations", "canDeciferHumanWriting", nullptr, SnapshotFieldKind::Bool);

    add("mutationRequirements_unlockRequiredMutations", "mutationRequirements", "unlockRequiredMutations", nullptr, SnapshotFieldKind::Array);
    add("mutationRequirements_fractureMovementTime", "mutationRequirements", "fractureMovementTime", nullptr, SnapshotFieldKind::Number);

    add("mutationProlificReproductionChild", "mutationProlificReproductionChild", nullptr, nullptr, SnapshotFieldKind::Number);

    {
        static const char* kSkinEffects[] = {
            "wetAmount","duckweedAmount","dryDuckweedAmount","mudAmount","dryMudAmount",
            "bloodAmount","dryBloodAmount","dirtAmount","dustAmount","vomitAmount"
        };
        for (const char* k : kSkinEffects) f.push_back({ std::string("skinEffects_") + k, "skinEffects", k, "", SnapshotFieldKind::Number });
    }

    add("wetDirection", "wetDirection", nullptr, nullptr, SnapshotFieldKind::Number);
    add("isSheltered", "isSheltered", nullptr, nullptr, SnapshotFieldKind::Bool);
    add("canUseSpawnCode", "canUseSpawnCode", nullptr, nullptr, SnapshotFieldKind::Bool);
    add("spawnCodeTimesUsed", "spawnCodeTimesUsed", nullptr, nullptr, SnapshotFieldKind::Number);
    add("elderReplicationStacksAmount", "elderReplicationStacksAmount", nullptr, nullptr, SnapshotFieldKind::Number);

    for (int i = 1; i <= 10; ++i) {
        std::string seg2 = "cond" + std::to_string(i);
        f.push_back({ "eligiblePrime_" + seg2, "eligiblePrime", seg2, "", SnapshotFieldKind::Bool });
    }
    add("eligiblePrime_isEligiblePrime", "eligiblePrime", "isEligiblePrime", nullptr, SnapshotFieldKind::Bool);

    {
        static const char* kEggFields[] = { "exists","progress","carb","lipid","protein" };
        for (int i = 0; i < 4; ++i) {
            std::string egg = "egg" + std::to_string(i);
            for (const char* ef : kEggFields) {
                SnapshotFieldKind k = (std::string(ef) == "exists") ? SnapshotFieldKind::Bool : SnapshotFieldKind::Number;
                f.push_back({ "eggs_" + egg + "_" + ef, "eggs", egg, ef, k });
            }
        }
    }

    add("howDied", "howDied", nullptr, nullptr, SnapshotFieldKind::String);

    // sqlColumn defaults to name for every field — set here in one pass
    // rather than touching each of the ~15 construction sites above
    // (several are loop-generated). Only "key" needs the override.
    for (auto& spec : f) {
        // "key" is a reserved word; "id" collides with the snapshot table's own
        // AUTO_INCREMENT primary key. SQL-column rename only - the JSON field names are unchanged.
        if (spec.name == "key")      spec.sqlColumn = "dino_key";
        else if (spec.name == "id")  spec.sqlColumn = "dino_id";
        else                         spec.sqlColumn = spec.name;
    }

    return f; // 173 entries — see schema.sql's player_dino_snapshot_fields comment for the running total
}

bool UseWideSnapshots()
{
    return ETUM::g_cfg.snapshotStorageMode == "wide";
}

const ETUM::json::JsonValue* WalkFieldPath(const ETUM::json::JsonValue& root, const SnapshotFieldSpec& spec)
{
    const ETUM::json::JsonValue* cur = root.find(spec.seg1);
    if (!cur || spec.seg2.empty()) return cur;
    cur = cur->find(spec.seg2);
    if (!cur || spec.seg3.empty()) return cur;
    return cur->find(spec.seg3);
}

// Used both for the 4 array fields' stored value AND (recursively) if a
// leaf turns out to be an object/null, which shouldn't happen for any of
// the 173 known fields but is handled rather than crashing on
// unexpected input.
std::string ReserializeJsonValue(const ETUM::json::JsonValue& v)
{
    switch (v.type) {
        case ETUM::json::JsonValue::Type::Bool:   return v.boolVal ? "true" : "false";
        case ETUM::json::JsonValue::Type::Number: {
            if (v.numVal == std::floor(v.numVal) && std::fabs(v.numVal) < 1e15) {
                char buf[32]; snprintf(buf, sizeof(buf), "%lld", (long long)v.numVal); return buf;
            }
            char buf[48]; snprintf(buf, sizeof(buf), "%g", v.numVal); return buf;
        }
        case ETUM::json::JsonValue::Type::String:
            return "\"" + ETUM::companion::json::JsonEscape(v.strVal) + "\"";
        case ETUM::json::JsonValue::Type::Array: {
            std::string out = "[";
            for (size_t i = 0; i < v.arrVal.size(); ++i) { if (i) out += ","; out += ReserializeJsonValue(v.arrVal[i]); }
            return out + "]";
        }
        case ETUM::json::JsonValue::Type::Object: {
            std::string out = "{";
            bool first = true;
            for (const auto& kv : v.objVal) {
                if (!first) out += ","; first = false;
                out += "\"" + ETUM::companion::json::JsonEscape(kv.first) + "\":" + ReserializeJsonValue(kv.second);
            }
            return out + "}";
        }
        default: return "null";
    }
}

// FormatLeafForStorage (which turned
// every leaf into a generic string for the old field_value column) was
// removed here — dbInsertSnapshotWide now binds each leaf as its own
// typed value (BindDouble/BindBool/BindString) directly against a real
// typed column, so there's no longer a generic string-formatting step on
// the write side at all. ReserializeJsonValue (just above) is still used,
// for the 4 array-type columns only.

// ── Rebuild: wide rows -> the same JSON text SerializeToJson would have
// produced, so every existing consumer (ParseJsonToSnapshot, the
// companion app, etc.) keeps working completely unchanged regardless of
// which storage mode produced the data.
struct FieldBuildNode {
    std::unordered_map<std::string, FieldBuildNode> children;
    std::vector<std::string> order; // child names in first-insert order (== spec/file order), so the rebuilt JSON has the same key order SerializeToJson writes
    bool hasValue = false;
    SnapshotFieldKind kind = SnapshotFieldKind::String;
    std::string value;
};

void InsertFieldValue(FieldBuildNode& root, const SnapshotFieldSpec& spec, const std::string& value)
{
    auto child = [](FieldBuildNode& parent, const std::string& name) -> FieldBuildNode* {
        auto it = parent.children.find(name);
        if (it == parent.children.end()) {
            parent.order.push_back(name);
            it = parent.children.emplace(name, FieldBuildNode{}).first;
        }
        return &it->second;
    };
    FieldBuildNode* cur = child(root, spec.seg1);
    if (!spec.seg2.empty()) {
        cur = child(*cur, spec.seg2);
        if (!spec.seg3.empty()) cur = child(*cur, spec.seg3);
    }
    cur->hasValue = true;
    cur->kind = spec.kind;
    cur->value = value;
}

std::string SerializeFieldNode(const FieldBuildNode& node)
{
    if (node.hasValue && node.children.empty()) {
        switch (node.kind) {
            case SnapshotFieldKind::String: return "\"" + ETUM::companion::json::JsonEscape(node.value) + "\"";
            // MySQL hands a TINYINT(1) back as the text "1"/"0". JsonValue::asBool()
            // only accepts a real JSON true/false (a Number 1 reads as the default,
            // false), so passing "1" straight through made EVERY bool field load as
            // false from MySQL (isFemale, egg exists, negativeEffects_*, eligiblePrime_*,
            // isSheltered, canUseSpawnCode ...). Normalise to true/false here.
            case SnapshotFieldKind::Bool:   return (node.value == "1" || node.value == "true" || node.value == "TRUE") ? "true" : "false";
            case SnapshotFieldKind::Array:  return node.value.empty() ? "[]" : node.value; // already valid JSON array text
            case SnapshotFieldKind::Number:
            default:                        return node.value.empty() ? "0" : node.value;
        }
    }
    std::string out = "{";
    bool first = true;
    for (const auto& name : node.order) {
        if (!first) out += ","; first = false;
        out += "\"" + name + "\":" + SerializeFieldNode(node.children.at(name));
    }
    return out + "}";
}

// field_name -> spec, built once. The spec table itself (BuildSnapshotFieldSpecs)
// is also only built once, both function-local statics so there's no
// static-init-order dependency on anything else in this file.
const std::unordered_map<std::string, const SnapshotFieldSpec*>& SnapshotFieldsByName()
{
    static const std::vector<SnapshotFieldSpec> kSpecs = BuildSnapshotFieldSpecs();
    static const std::unordered_map<std::string, const SnapshotFieldSpec*> kByName = [] {
        std::unordered_map<std::string, const SnapshotFieldSpec*> m;
        for (const auto& s : kSpecs) m[s.name] = &s;
        return m;
    }();
    return kByName;
}

// rs must hold exactly one row — the
// one capture being rebuilt — with all 176 columns (steam_id64,
// base_name, captured_at_ms + the 173 field columns). Reuses
// InsertFieldValue/SerializeFieldNode completely unchanged from the old
// EAV version: the only thing that changed is WHERE each (spec, value)
// pair comes from — a named column on one row now, instead of a
// (field_name, field_value) pair on one of many rows.
// Moved up from further down in this
// file — RebuildSnapshotJsonFromWideRow below is now its first user, and
// C++ needs the definition to appear before that use (no header
// declaration for file-local anonymous-namespace helpers in this file's
// own convention).
size_t ColumnIndex(const ETUM::mysql::ResultSet& rs, const char* name)
{
    const auto& names = rs.columnNames();
    for (size_t i = 0; i < names.size(); ++i) if (names[i] == name) return i;
    return SIZE_MAX;
}

// Lower-level core: given a column-name list and ONE row from any table
// using the shared 173-field wide shape (player_dino_snapshot_fields OR
// player_live_dino — both have identical field columns, just different
// identity columns alongside them), rebuilds the JSON text. Split out
// from RebuildSnapshotJsonFromWideRow so the live-dino transfer code's
// multi-row read (ReadAllLiveRows, further down) can reuse it per-row
// without needing a single-row ResultSet wrapper for each one.
std::string RebuildSnapshotJsonFromColumns(const std::vector<std::string>& colNames, const ETUM::mysql::Row& row)
{
    static const std::vector<SnapshotFieldSpec> kSpecs = BuildSnapshotFieldSpecs();
    FieldBuildNode root;
    for (const auto& spec : kSpecs) {
        size_t c = SIZE_MAX;
        for (size_t i = 0; i < colNames.size(); ++i) if (colNames[i] == spec.sqlColumn) { c = i; break; }
        if (c == SIZE_MAX || c >= row.size() || !row[c].has_value()) continue; // NULL/missing column — leaf just doesn't get inserted, same "absent field" tolerance as before
        InsertFieldValue(root, spec, *row[c]);
    }
    return SerializeFieldNode(root);
}

std::string RebuildSnapshotJsonFromWideRow(const ETUM::mysql::ResultSet& rs)
{
    if (rs.empty()) return {};
    return RebuildSnapshotJsonFromColumns(rs.columnNames(), rs.rows()[0]);
}

// Writes one capture as ONE row with
// 173 real columns, via PreparedStatement — this now fits that API
// perfectly (single row, up to 176 bound values), unlike the old EAV
// version which needed a hand-built batched INSERT because
// PreparedStatement has no multi-row bind. Column list is generated (not
// hand-transcribed) directly from kSpecs' own sqlColumn/declaration
// order, which matches schema.sql's player_dino_snapshot_fields column
// order exactly — both were produced from the same source list.
bool dbInsertSnapshotWide(const std::wstring& steamId64, const std::wstring& baseName,
    uint64_t capturedAtEpochMs, const std::string& snapshotJson)
{
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(snapshotJson, root) || !root.isObject()) {
        LOG_WARN("[DinoFolders] dbInsertSnapshotWide: failed to parse snapshot JSON for %ls base %ls — nothing written",
            steamId64.c_str(), baseName.c_str());
        return false;
    }

    static const std::vector<SnapshotFieldSpec> kSpecs = BuildSnapshotFieldSpecs();

    std::string sql = "INSERT INTO player_dino_snapshot_fields ("
        "steam_id64, base_name, captured_at_ms, capturedAtMs, captureReason, steamId, "
        "characterPtr, dino_key, dino_id, mateId, mateName, classPath, ancestors, customizer_isFemale, "
        "customizer_skinVariation, customizer_patternIndex, customizer_themeIndex, "
        "customizer_maleDisplayColor_r, customizer_maleDisplayColor_g, "
        "customizer_maleDisplayColor_b, customizer_maleDisplayColor_a, customizer_markingsColor_r, "
        "customizer_markingsColor_g, customizer_markingsColor_b, customizer_markingsColor_a, "
        "customizer_bodyColor_r, customizer_bodyColor_g, customizer_bodyColor_b, "
        "customizer_bodyColor_a, customizer_flankColor_r, customizer_flankColor_g, "
        "customizer_flankColor_b, customizer_flankColor_a, customizer_underbellyColor_r, "
        "customizer_underbellyColor_g, customizer_underbellyColor_b, customizer_underbellyColor_a, "
        "customizer_teethColor_r, customizer_teethColor_g, customizer_teethColor_b, "
        "customizer_teethColor_a, customizer_mouthColor_r, customizer_mouthColor_g, "
        "customizer_mouthColor_b, customizer_mouthColor_a, customizer_clawsColor_r, "
        "customizer_clawsColor_g, customizer_clawsColor_b, customizer_clawsColor_a, "
        "customizer_detail1Color_r, customizer_detail1Color_g, customizer_detail1Color_b, "
        "customizer_detail1Color_a, customizer_eyesColor_r, customizer_eyesColor_g, "
        "customizer_eyesColor_b, customizer_eyesColor_a, customizer_skinCode, location_x, "
        "location_y, location_z, yaw, growth, health, stamina, hunger, thirst, oxygen, blood, "
        "lockedDamage, maxStamina, maxHunger, maxThirst, groupId, mouthGore, bleedingDamages, "
        "bleedingTimers, vomitDuration, nutrients_carbValue, nutrients_proteinValue, "
        "nutrients_lipidValue, nutrients_lastNutrientEaten, nutrients_malnutrition, "
        "nutrients_bonesValue, nutrients_cannibalValue, nutrients_magyValue, "
        "nutrients_rottenFleshValue, nutrients_mushroomsValue, headFracturedHealth, "
        "bodyFracturedHealth, legsFracturedHealth, dietMeter, special1, hallucinationMeter, "
        "negativeEffects_slovenly, negativeEffects_fluidDeficient, negativeEffects_hasCataracts, "
        "negativeEffects_glassBones, negativeEffects_isSickState, negativeEffects_isHeadFractured, "
        "negativeEffects_isBodyFractured, negativeEffects_isLegsFractured, mutations_slot1, "
        "mutations_slot2, mutations_slot3, mutations_slot4, mutations_parentSlot1, "
        "mutations_parentSlot2, mutations_parentSlot3, mutations_parentSlot4, "
        "mutations_elderSlot1A, mutations_elderSlot2A, mutations_elderSlot3A, "
        "mutations_elderSlot4A, mutations_elderSlot1B, mutations_elderSlot2B, "
        "mutations_elderSlot3B, mutations_elderSlot4B, mutations_photosyntheticTissueStatAdder, "
        "mutations_photosynthesisStatAdder, mutations_nocturnalStatAdder, "
        "mutations_featherweightTimeReducer, mutations_hydrodynamicSwimSpeedAdder, "
        "mutations_canPitOrgan, mutations_waderMultiplier, mutations_canDeciferHumanWriting, "
        "mutationRequirements_unlockRequiredMutations, mutationRequirements_fractureMovementTime, "
        "mutationProlificReproductionChild, skinEffects_wetAmount, skinEffects_duckweedAmount, "
        "skinEffects_dryDuckweedAmount, skinEffects_mudAmount, skinEffects_dryMudAmount, "
        "skinEffects_bloodAmount, skinEffects_dryBloodAmount, skinEffects_dirtAmount, "
        "skinEffects_dustAmount, skinEffects_vomitAmount, wetDirection, isSheltered, "
        "canUseSpawnCode, spawnCodeTimesUsed, elderReplicationStacksAmount, eligiblePrime_cond1, "
        "eligiblePrime_cond2, eligiblePrime_cond3, eligiblePrime_cond4, eligiblePrime_cond5, "
        "eligiblePrime_cond6, eligiblePrime_cond7, eligiblePrime_cond8, eligiblePrime_cond9, "
        "eligiblePrime_cond10, eligiblePrime_isEligiblePrime, eggs_egg0_exists, "
        "eggs_egg0_progress, eggs_egg0_carb, eggs_egg0_lipid, eggs_egg0_protein, eggs_egg1_exists, "
        "eggs_egg1_progress, eggs_egg1_carb, eggs_egg1_lipid, eggs_egg1_protein, eggs_egg2_exists, "
        "eggs_egg2_progress, eggs_egg2_carb, eggs_egg2_lipid, eggs_egg2_protein, eggs_egg3_exists, "
        "eggs_egg3_progress, eggs_egg3_carb, eggs_egg3_lipid, eggs_egg3_protein, howDied"
        ") VALUES ("
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?"
        ")";

    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare(sql)) {
        LOG_WARN("[DinoFolders] dbInsertSnapshotWide prepare failed for %ls base %ls: %hs",
            steamId64.c_str(), baseName.c_str(), st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindInt64((int64_t)capturedAtEpochMs);

    for (const auto& spec : kSpecs) {
        const ETUM::json::JsonValue* leaf = WalkFieldPath(root, spec);
        switch (spec.kind) {
            case SnapshotFieldKind::Number:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::Number) st.BindDouble(leaf->numVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::Bool:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::Bool) st.BindBool(leaf->boolVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::String:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::String) st.BindString(leaf->strVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::Array:
                // Always a real value (not NULL) — an absent/malformed
                // array field is stored as an empty JSON array rather
                // than NULL, so a later read always gets valid JSON text
                // back for these 4 columns.
                st.BindString(leaf ? ReserializeJsonValue(*leaf) : std::string("[]"));
                break;
        }
    }

    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbInsertSnapshotWide execute failed for %ls base %ls: %hs",
            steamId64.c_str(), baseName.c_str(), st.LastError().c_str());
        return false;
    }
    return true;
}

// mod_dino_restore.cpp has its own WallClockEpochMs() (deliberately
// wall-clock, not GetTickCount64 — see that function's own comment) but
// doesn't export it via the header, so this is a local equivalent rather
// than a cross-TU dependency. Used only for the two call sites below that
// have no caller-supplied epoch value of their own (MarkCurrentDinoStored/
// MarkCurrentDinoTempStored write a flat summary in file mode, with no
// per-capture timestamp at all — see dbInsertSnapshot's own call sites).
uint64_t WallClockEpochMsLocal()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Originally wrote NOW(3)
// here instead of taking the real capture time — that would have silently
// broken ReadSnapshotJson/ListSnapshotTimestamps's ability to look a
// specific capture back up by the epoch value the caller/file name
// actually used. Fixed to take and store the real value before anything
// downstream came to depend on the wrong one.
bool dbInsertSnapshot(const std::wstring& steamId64, const std::wstring& baseName,
    uint64_t capturedAtEpochMs, const std::string& snapshotJson)
{
    // This is the one choke point every capture write
    // goes through (WriteActiveSnapshot, MarkCurrentDinoStored,
    // MarkCurrentDinoTempStored, CreateStoredDinoFromSnapshot) — branching
    // here is what gives all of them wide-mode support without touching
    // any of those call sites individually.
    if (UseWideSnapshots()) return dbInsertSnapshotWide(steamId64, baseName, capturedAtEpochMs, snapshotJson);

    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("INSERT INTO player_dino_snapshots (steam_id64, base_name, captured_at_ms, snapshot_json) "
                     "VALUES (?, ?, ?, ?)"))
    {
        LOG_WARN("[DinoFolders] dbInsertSnapshot prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    st.BindInt64((int64_t)capturedAtEpochMs);
    st.BindString(snapshotJson);
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbInsertSnapshot execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// Escapes then re-applies SQL LIKE wildcard escaping on top — species
// names are sanitized (SanitizeSegment) before reaching here, but '_'
// and '%' are ordinary, legal filename characters that are NOT stripped
// by that pass, and both are live wildcards in a LIKE pattern.
std::string EscapeForLike(ETUM::mysql::Connection& conn, const std::string& raw)
{
    std::string escaped;
    escaped.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\' || c == '_' || c == '%') escaped.push_back('\\');
        escaped.push_back(c);
    }
    return conn.Escape(escaped);
}

// DB equivalent of FindAdoptableActiveFolder — see that function's own
// comment for why this exists (relog/restart durability). Picks the
// active life of this species with the newest capture (or, if it has no
// captures yet, is still a valid pick — same "0 newest, still eligible"
// behavior ListSuffixedFolders/FindAdoptableActiveFolder have on the file
// side for a just-created empty folder).
std::wstring dbFindAdoptableActiveLife(const std::wstring& steamId64, const std::wstring& species)
{
    // Only the table name differs between modes — every row in either one
    // carries captured_at_ms, so the MAX()-per-base_name grouping itself
    // is identical either way.
    const char* snapshotTable = UseWideSnapshots() ? "player_dino_snapshot_fields" : "player_dino_snapshots";
    std::string pattern = EscapeForLike(s_mysql, ToNarrow(species)) + "\\_%";
    std::string sql =
        "SELECT l.base_name AS base_name, "
        "COALESCE((SELECT MAX(s.captured_at_ms) FROM " + std::string(snapshotTable) + " s "
        "          WHERE s.steam_id64 = l.steam_id64 AND s.base_name = l.base_name), 0) AS newest "
        "FROM player_dino_lives l "
        "WHERE l.steam_id64 = '" + s_mysql.Escape(ToNarrow(steamId64)) + "' "
        "AND l.state = 'active' AND l.base_name LIKE '" + pattern + "' ESCAPE '\\\\' "
        "ORDER BY newest DESC LIMIT 1";

    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return {};
    auto v = rs.firstRow("base_name");
    return v.has_value() ? ToWide(*v) : std::wstring();
}

std::wstring dbReadSnapshotKeyForLife(const std::wstring& steamId64, const std::wstring& baseName)
{
    std::string sql = "SELECT snapshot_key FROM player_dino_lives WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) + "'";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return {};
    auto v = rs.firstRow("snapshot_key");
    return v.has_value() ? ToWide(*v) : std::wstring();
}

bool dbWriteSnapshotKeyForLife(const std::wstring& steamId64, const std::wstring& baseName, const std::wstring& key)
{
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("UPDATE player_dino_lives SET snapshot_key = ? WHERE steam_id64 = ? AND base_name = ?")) {
        LOG_WARN("[DinoFolders] dbWriteSnapshotKeyForLife prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(key));
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbWriteSnapshotKeyForLife execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// DB equivalent of ListSuffixedFolders(steamId64, state) when all that's
// needed is the base_name list (tempstore trio's use — the fuller
// DinoFolderSummary-returning ListDeadDinos/ListStoredDinos are part of
// the next slice).
std::vector<std::wstring> dbListLifeBaseNames(const std::wstring& steamId64, const char* state)
{
    std::string sql = "SELECT base_name FROM player_dino_lives WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND state = '" + state + "'";
    ETUM::mysql::ResultSet rs;
    std::vector<std::wstring> out;
    if (!s_mysql.Query(sql, &rs)) return out;

    // firstRow() only answers "one row, look up by name" — walk
    // columnNames/rows directly here since this can be a multi-row result.
    size_t col = 0;
    const auto& names = rs.columnNames();
    for (; col < names.size(); ++col) if (names[col] == "base_name") break;
    if (col == names.size()) return out;
    for (const auto& row : rs.rows()) {
        if (col < row.size() && row[col].has_value()) out.push_back(ToWide(*row[col]));
    }
    return out;
}

// Deletes the life row — player_dino_snapshots rows for it cascade via the
// FK (ON DELETE CASCADE, see schema.sql). Used for the "displaced active
// dino below growth threshold" branch in LoadStoredDino/RestoreDeadDino,
// which on the file side is a plain fs::remove_all — this is the DB
// equivalent of discarding a life entirely, not a state transition.
bool dbDeleteLife(const std::wstring& steamId64, const std::wstring& baseName)
{
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("DELETE FROM player_dino_lives WHERE steam_id64 = ? AND base_name = ?")) {
        LOG_WARN("[DinoFolders] dbDeleteLife prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbDeleteLife execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// UPSERT across the same 173 real
// columns player_dino_snapshot_fields uses (see that table's own schema
// comment — identical DinoFullSnapshot shape, just one always-current
// row instead of history) — was a single payload_json blob column
// before. Column list/placeholders/ON DUPLICATE KEY UPDATE clause are
// generated from the same source list as dbInsertSnapshotWide's own INSERT,
// just without base_name/captured_at_ms (steam_id64 alone is the key
// here) and with an UPDATE clause since this is an upsert, not an
// append.
bool dbUpsertLiveDino(const std::wstring& steamId64, const std::string& jsonPayload)
{
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(jsonPayload, root) || !root.isObject()) {
        LOG_WARN("[DinoFolders] dbUpsertLiveDino: failed to parse JSON for %ls — nothing written", steamId64.c_str());
        return false;
    }
    if (!dbEnsurePlayerRow(steamId64)) return false;

    static const std::vector<SnapshotFieldSpec> kSpecs = BuildSnapshotFieldSpecs();

    std::string sql = "INSERT INTO player_live_dino ("
        "steam_id64, capturedAtMs, captureReason, steamId, characterPtr, dino_key, dino_id, mateId, "
        "mateName, classPath, ancestors, customizer_isFemale, customizer_skinVariation, "
        "customizer_patternIndex, customizer_themeIndex, customizer_maleDisplayColor_r, "
        "customizer_maleDisplayColor_g, customizer_maleDisplayColor_b, "
        "customizer_maleDisplayColor_a, customizer_markingsColor_r, customizer_markingsColor_g, "
        "customizer_markingsColor_b, customizer_markingsColor_a, customizer_bodyColor_r, "
        "customizer_bodyColor_g, customizer_bodyColor_b, customizer_bodyColor_a, "
        "customizer_flankColor_r, customizer_flankColor_g, customizer_flankColor_b, "
        "customizer_flankColor_a, customizer_underbellyColor_r, customizer_underbellyColor_g, "
        "customizer_underbellyColor_b, customizer_underbellyColor_a, customizer_teethColor_r, "
        "customizer_teethColor_g, customizer_teethColor_b, customizer_teethColor_a, "
        "customizer_mouthColor_r, customizer_mouthColor_g, customizer_mouthColor_b, "
        "customizer_mouthColor_a, customizer_clawsColor_r, customizer_clawsColor_g, "
        "customizer_clawsColor_b, customizer_clawsColor_a, customizer_detail1Color_r, "
        "customizer_detail1Color_g, customizer_detail1Color_b, customizer_detail1Color_a, "
        "customizer_eyesColor_r, customizer_eyesColor_g, customizer_eyesColor_b, "
        "customizer_eyesColor_a, customizer_skinCode, location_x, location_y, location_z, yaw, "
        "growth, health, stamina, hunger, thirst, oxygen, blood, lockedDamage, maxStamina, "
        "maxHunger, maxThirst, groupId, mouthGore, bleedingDamages, bleedingTimers, vomitDuration, "
        "nutrients_carbValue, nutrients_proteinValue, nutrients_lipidValue, "
        "nutrients_lastNutrientEaten, nutrients_malnutrition, nutrients_bonesValue, "
        "nutrients_cannibalValue, nutrients_magyValue, nutrients_rottenFleshValue, "
        "nutrients_mushroomsValue, headFracturedHealth, bodyFracturedHealth, legsFracturedHealth, "
        "dietMeter, special1, hallucinationMeter, negativeEffects_slovenly, "
        "negativeEffects_fluidDeficient, negativeEffects_hasCataracts, negativeEffects_glassBones, "
        "negativeEffects_isSickState, negativeEffects_isHeadFractured, "
        "negativeEffects_isBodyFractured, negativeEffects_isLegsFractured, mutations_slot1, "
        "mutations_slot2, mutations_slot3, mutations_slot4, mutations_parentSlot1, "
        "mutations_parentSlot2, mutations_parentSlot3, mutations_parentSlot4, "
        "mutations_elderSlot1A, mutations_elderSlot2A, mutations_elderSlot3A, "
        "mutations_elderSlot4A, mutations_elderSlot1B, mutations_elderSlot2B, "
        "mutations_elderSlot3B, mutations_elderSlot4B, mutations_photosyntheticTissueStatAdder, "
        "mutations_photosynthesisStatAdder, mutations_nocturnalStatAdder, "
        "mutations_featherweightTimeReducer, mutations_hydrodynamicSwimSpeedAdder, "
        "mutations_canPitOrgan, mutations_waderMultiplier, mutations_canDeciferHumanWriting, "
        "mutationRequirements_unlockRequiredMutations, mutationRequirements_fractureMovementTime, "
        "mutationProlificReproductionChild, skinEffects_wetAmount, skinEffects_duckweedAmount, "
        "skinEffects_dryDuckweedAmount, skinEffects_mudAmount, skinEffects_dryMudAmount, "
        "skinEffects_bloodAmount, skinEffects_dryBloodAmount, skinEffects_dirtAmount, "
        "skinEffects_dustAmount, skinEffects_vomitAmount, wetDirection, isSheltered, "
        "canUseSpawnCode, spawnCodeTimesUsed, elderReplicationStacksAmount, eligiblePrime_cond1, "
        "eligiblePrime_cond2, eligiblePrime_cond3, eligiblePrime_cond4, eligiblePrime_cond5, "
        "eligiblePrime_cond6, eligiblePrime_cond7, eligiblePrime_cond8, eligiblePrime_cond9, "
        "eligiblePrime_cond10, eligiblePrime_isEligiblePrime, eggs_egg0_exists, "
        "eggs_egg0_progress, eggs_egg0_carb, eggs_egg0_lipid, eggs_egg0_protein, eggs_egg1_exists, "
        "eggs_egg1_progress, eggs_egg1_carb, eggs_egg1_lipid, eggs_egg1_protein, eggs_egg2_exists, "
        "eggs_egg2_progress, eggs_egg2_carb, eggs_egg2_lipid, eggs_egg2_protein, eggs_egg3_exists, "
        "eggs_egg3_progress, eggs_egg3_carb, eggs_egg3_lipid, eggs_egg3_protein, howDied"
        ") VALUES ("
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?"
        ") ON DUPLICATE KEY UPDATE "
        "capturedAtMs=VALUES(capturedAtMs), captureReason=VALUES(captureReason), "
        "steamId=VALUES(steamId), characterPtr=VALUES(characterPtr), dino_key=VALUES(dino_key), "
        "dino_id=VALUES(dino_id), mateId=VALUES(mateId), mateName=VALUES(mateName), "
        "classPath=VALUES(classPath), ancestors=VALUES(ancestors), "
        "customizer_isFemale=VALUES(customizer_isFemale), "
        "customizer_skinVariation=VALUES(customizer_skinVariation), "
        "customizer_patternIndex=VALUES(customizer_patternIndex), "
        "customizer_themeIndex=VALUES(customizer_themeIndex), "
        "customizer_maleDisplayColor_r=VALUES(customizer_maleDisplayColor_r), "
        "customizer_maleDisplayColor_g=VALUES(customizer_maleDisplayColor_g), "
        "customizer_maleDisplayColor_b=VALUES(customizer_maleDisplayColor_b), "
        "customizer_maleDisplayColor_a=VALUES(customizer_maleDisplayColor_a), "
        "customizer_markingsColor_r=VALUES(customizer_markingsColor_r), "
        "customizer_markingsColor_g=VALUES(customizer_markingsColor_g), "
        "customizer_markingsColor_b=VALUES(customizer_markingsColor_b), "
        "customizer_markingsColor_a=VALUES(customizer_markingsColor_a), "
        "customizer_bodyColor_r=VALUES(customizer_bodyColor_r), "
        "customizer_bodyColor_g=VALUES(customizer_bodyColor_g), "
        "customizer_bodyColor_b=VALUES(customizer_bodyColor_b), "
        "customizer_bodyColor_a=VALUES(customizer_bodyColor_a), "
        "customizer_flankColor_r=VALUES(customizer_flankColor_r), "
        "customizer_flankColor_g=VALUES(customizer_flankColor_g), "
        "customizer_flankColor_b=VALUES(customizer_flankColor_b), "
        "customizer_flankColor_a=VALUES(customizer_flankColor_a), "
        "customizer_underbellyColor_r=VALUES(customizer_underbellyColor_r), "
        "customizer_underbellyColor_g=VALUES(customizer_underbellyColor_g), "
        "customizer_underbellyColor_b=VALUES(customizer_underbellyColor_b), "
        "customizer_underbellyColor_a=VALUES(customizer_underbellyColor_a), "
        "customizer_teethColor_r=VALUES(customizer_teethColor_r), "
        "customizer_teethColor_g=VALUES(customizer_teethColor_g), "
        "customizer_teethColor_b=VALUES(customizer_teethColor_b), "
        "customizer_teethColor_a=VALUES(customizer_teethColor_a), "
        "customizer_mouthColor_r=VALUES(customizer_mouthColor_r), "
        "customizer_mouthColor_g=VALUES(customizer_mouthColor_g), "
        "customizer_mouthColor_b=VALUES(customizer_mouthColor_b), "
        "customizer_mouthColor_a=VALUES(customizer_mouthColor_a), "
        "customizer_clawsColor_r=VALUES(customizer_clawsColor_r), "
        "customizer_clawsColor_g=VALUES(customizer_clawsColor_g), "
        "customizer_clawsColor_b=VALUES(customizer_clawsColor_b), "
        "customizer_clawsColor_a=VALUES(customizer_clawsColor_a), "
        "customizer_detail1Color_r=VALUES(customizer_detail1Color_r), "
        "customizer_detail1Color_g=VALUES(customizer_detail1Color_g), "
        "customizer_detail1Color_b=VALUES(customizer_detail1Color_b), "
        "customizer_detail1Color_a=VALUES(customizer_detail1Color_a), "
        "customizer_eyesColor_r=VALUES(customizer_eyesColor_r), "
        "customizer_eyesColor_g=VALUES(customizer_eyesColor_g), "
        "customizer_eyesColor_b=VALUES(customizer_eyesColor_b), "
        "customizer_eyesColor_a=VALUES(customizer_eyesColor_a), "
        "customizer_skinCode=VALUES(customizer_skinCode), location_x=VALUES(location_x), "
        "location_y=VALUES(location_y), location_z=VALUES(location_z), yaw=VALUES(yaw), "
        "growth=VALUES(growth), health=VALUES(health), stamina=VALUES(stamina), "
        "hunger=VALUES(hunger), thirst=VALUES(thirst), oxygen=VALUES(oxygen), blood=VALUES(blood), "
        "lockedDamage=VALUES(lockedDamage), maxStamina=VALUES(maxStamina), "
        "maxHunger=VALUES(maxHunger), maxThirst=VALUES(maxThirst), groupId=VALUES(groupId), "
        "mouthGore=VALUES(mouthGore), bleedingDamages=VALUES(bleedingDamages), "
        "bleedingTimers=VALUES(bleedingTimers), vomitDuration=VALUES(vomitDuration), "
        "nutrients_carbValue=VALUES(nutrients_carbValue), "
        "nutrients_proteinValue=VALUES(nutrients_proteinValue), "
        "nutrients_lipidValue=VALUES(nutrients_lipidValue), "
        "nutrients_lastNutrientEaten=VALUES(nutrients_lastNutrientEaten), "
        "nutrients_malnutrition=VALUES(nutrients_malnutrition), "
        "nutrients_bonesValue=VALUES(nutrients_bonesValue), "
        "nutrients_cannibalValue=VALUES(nutrients_cannibalValue), "
        "nutrients_magyValue=VALUES(nutrients_magyValue), "
        "nutrients_rottenFleshValue=VALUES(nutrients_rottenFleshValue), "
        "nutrients_mushroomsValue=VALUES(nutrients_mushroomsValue), "
        "headFracturedHealth=VALUES(headFracturedHealth), "
        "bodyFracturedHealth=VALUES(bodyFracturedHealth), "
        "legsFracturedHealth=VALUES(legsFracturedHealth), dietMeter=VALUES(dietMeter), "
        "special1=VALUES(special1), hallucinationMeter=VALUES(hallucinationMeter), "
        "negativeEffects_slovenly=VALUES(negativeEffects_slovenly), "
        "negativeEffects_fluidDeficient=VALUES(negativeEffects_fluidDeficient), "
        "negativeEffects_hasCataracts=VALUES(negativeEffects_hasCataracts), "
        "negativeEffects_glassBones=VALUES(negativeEffects_glassBones), "
        "negativeEffects_isSickState=VALUES(negativeEffects_isSickState), "
        "negativeEffects_isHeadFractured=VALUES(negativeEffects_isHeadFractured), "
        "negativeEffects_isBodyFractured=VALUES(negativeEffects_isBodyFractured), "
        "negativeEffects_isLegsFractured=VALUES(negativeEffects_isLegsFractured), "
        "mutations_slot1=VALUES(mutations_slot1), mutations_slot2=VALUES(mutations_slot2), "
        "mutations_slot3=VALUES(mutations_slot3), mutations_slot4=VALUES(mutations_slot4), "
        "mutations_parentSlot1=VALUES(mutations_parentSlot1), "
        "mutations_parentSlot2=VALUES(mutations_parentSlot2), "
        "mutations_parentSlot3=VALUES(mutations_parentSlot3), "
        "mutations_parentSlot4=VALUES(mutations_parentSlot4), "
        "mutations_elderSlot1A=VALUES(mutations_elderSlot1A), "
        "mutations_elderSlot2A=VALUES(mutations_elderSlot2A), "
        "mutations_elderSlot3A=VALUES(mutations_elderSlot3A), "
        "mutations_elderSlot4A=VALUES(mutations_elderSlot4A), "
        "mutations_elderSlot1B=VALUES(mutations_elderSlot1B), "
        "mutations_elderSlot2B=VALUES(mutations_elderSlot2B), "
        "mutations_elderSlot3B=VALUES(mutations_elderSlot3B), "
        "mutations_elderSlot4B=VALUES(mutations_elderSlot4B), "
        "mutations_photosyntheticTissueStatAdder=VALUES(mutations_photosyntheticTissueStatAdder), "
        "mutations_photosynthesisStatAdder=VALUES(mutations_photosynthesisStatAdder), "
        "mutations_nocturnalStatAdder=VALUES(mutations_nocturnalStatAdder), "
        "mutations_featherweightTimeReducer=VALUES(mutations_featherweightTimeReducer), "
        "mutations_hydrodynamicSwimSpeedAdder=VALUES(mutations_hydrodynamicSwimSpeedAdder), "
        "mutations_canPitOrgan=VALUES(mutations_canPitOrgan), "
        "mutations_waderMultiplier=VALUES(mutations_waderMultiplier), "
        "mutations_canDeciferHumanWriting=VALUES(mutations_canDeciferHumanWriting), "
        "mutationRequirements_unlockRequiredMutations=VALUES(mutationRequirements_unlockRequiredMutations), "
        "mutationRequirements_fractureMovementTime=VALUES(mutationRequirements_fractureMovementTime), "
        "mutationProlificReproductionChild=VALUES(mutationProlificReproductionChild), "
        "skinEffects_wetAmount=VALUES(skinEffects_wetAmount), "
        "skinEffects_duckweedAmount=VALUES(skinEffects_duckweedAmount), "
        "skinEffects_dryDuckweedAmount=VALUES(skinEffects_dryDuckweedAmount), "
        "skinEffects_mudAmount=VALUES(skinEffects_mudAmount), "
        "skinEffects_dryMudAmount=VALUES(skinEffects_dryMudAmount), "
        "skinEffects_bloodAmount=VALUES(skinEffects_bloodAmount), "
        "skinEffects_dryBloodAmount=VALUES(skinEffects_dryBloodAmount), "
        "skinEffects_dirtAmount=VALUES(skinEffects_dirtAmount), "
        "skinEffects_dustAmount=VALUES(skinEffects_dustAmount), "
        "skinEffects_vomitAmount=VALUES(skinEffects_vomitAmount), "
        "wetDirection=VALUES(wetDirection), isSheltered=VALUES(isSheltered), "
        "canUseSpawnCode=VALUES(canUseSpawnCode), spawnCodeTimesUsed=VALUES(spawnCodeTimesUsed), "
        "elderReplicationStacksAmount=VALUES(elderReplicationStacksAmount), "
        "eligiblePrime_cond1=VALUES(eligiblePrime_cond1), "
        "eligiblePrime_cond2=VALUES(eligiblePrime_cond2), "
        "eligiblePrime_cond3=VALUES(eligiblePrime_cond3), "
        "eligiblePrime_cond4=VALUES(eligiblePrime_cond4), "
        "eligiblePrime_cond5=VALUES(eligiblePrime_cond5), "
        "eligiblePrime_cond6=VALUES(eligiblePrime_cond6), "
        "eligiblePrime_cond7=VALUES(eligiblePrime_cond7), "
        "eligiblePrime_cond8=VALUES(eligiblePrime_cond8), "
        "eligiblePrime_cond9=VALUES(eligiblePrime_cond9), "
        "eligiblePrime_cond10=VALUES(eligiblePrime_cond10), "
        "eligiblePrime_isEligiblePrime=VALUES(eligiblePrime_isEligiblePrime), "
        "eggs_egg0_exists=VALUES(eggs_egg0_exists), eggs_egg0_progress=VALUES(eggs_egg0_progress), "
        "eggs_egg0_carb=VALUES(eggs_egg0_carb), eggs_egg0_lipid=VALUES(eggs_egg0_lipid), "
        "eggs_egg0_protein=VALUES(eggs_egg0_protein), eggs_egg1_exists=VALUES(eggs_egg1_exists), "
        "eggs_egg1_progress=VALUES(eggs_egg1_progress), eggs_egg1_carb=VALUES(eggs_egg1_carb), "
        "eggs_egg1_lipid=VALUES(eggs_egg1_lipid), eggs_egg1_protein=VALUES(eggs_egg1_protein), "
        "eggs_egg2_exists=VALUES(eggs_egg2_exists), eggs_egg2_progress=VALUES(eggs_egg2_progress), "
        "eggs_egg2_carb=VALUES(eggs_egg2_carb), eggs_egg2_lipid=VALUES(eggs_egg2_lipid), "
        "eggs_egg2_protein=VALUES(eggs_egg2_protein), eggs_egg3_exists=VALUES(eggs_egg3_exists), "
        "eggs_egg3_progress=VALUES(eggs_egg3_progress), eggs_egg3_carb=VALUES(eggs_egg3_carb), "
        "eggs_egg3_lipid=VALUES(eggs_egg3_lipid), eggs_egg3_protein=VALUES(eggs_egg3_protein), "
        "howDied=VALUES(howDied)"
        ;

    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare(sql)) {
        LOG_WARN("[DinoFolders] dbUpsertLiveDino prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    for (const auto& spec : kSpecs) {
        const ETUM::json::JsonValue* leaf = WalkFieldPath(root, spec);
        switch (spec.kind) {
            case SnapshotFieldKind::Number:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::Number) st.BindDouble(leaf->numVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::Bool:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::Bool) st.BindBool(leaf->boolVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::String:
                if (leaf && leaf->type == ETUM::json::JsonValue::Type::String) st.BindString(leaf->strVal);
                else st.BindNull();
                break;
            case SnapshotFieldKind::Array:
                st.BindString(leaf ? ReserializeJsonValue(*leaf) : std::string("[]"));
                break;
        }
    }
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbUpsertLiveDino execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

std::string dbPeekLiveDino(const std::wstring& steamId64)
{
    std::string sql = "SELECT * FROM player_live_dino WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "'";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return {};
    return RebuildSnapshotJsonFromWideRow(rs);
}

// DB equivalent of ListSuffixedFolders(steamId64, state) when the fuller
// DinoFolderSummary (count + newest) is needed, not just base names — used
// by ListDeadDinos/ListStoredDinos below. One GROUP BY query rather than
// N+1 dbSnapshotCountAndNewest calls.
std::vector<DinoFolderSummary> dbListLifeSummaries(const std::wstring& steamId64, const char* state)
{
    std::string sql =
        "SELECT l.base_name AS base_name, COUNT(s.id) AS cnt, "
        "COALESCE(MAX(s.captured_at_ms), 0) AS newest "
        "FROM player_dino_lives l "
        "LEFT JOIN player_dino_snapshots s ON s.steam_id64 = l.steam_id64 AND s.base_name = l.base_name "
        "WHERE l.steam_id64 = '" + s_mysql.Escape(ToNarrow(steamId64)) + "' AND l.state = '" + state + "' "
        "GROUP BY l.base_name";

    ETUM::mysql::ResultSet rs;
    std::vector<DinoFolderSummary> out;
    if (!s_mysql.Query(sql, &rs)) return out;

    size_t baseCol = ColumnIndex(rs, "base_name"), cntCol = ColumnIndex(rs, "cnt"), newestCol = ColumnIndex(rs, "newest");
    if (baseCol == SIZE_MAX || cntCol == SIZE_MAX || newestCol == SIZE_MAX) return out;
    for (const auto& row : rs.rows()) {
        DinoFolderSummary s;
        if (baseCol < row.size() && row[baseCol].has_value()) s.baseName = ToWide(*row[baseCol]);
        if (cntCol < row.size() && row[cntCol].has_value()) s.snapshotCount = (uint64_t)std::strtoull(row[cntCol]->c_str(), nullptr, 10);
        if (newestCol < row.size() && row[newestCol].has_value()) s.newestSnapshotEpochMs = (uint64_t)std::strtoull(row[newestCol]->c_str(), nullptr, 10);
        out.push_back(std::move(s));
    }
    return out;
}

// Single-life version of the above — GetActiveDino already knows baseName
// (from s_active) so this skips the lives-table join entirely.
DinoFolderSummary dbSnapshotCountAndNewest(const std::wstring& steamId64, const std::wstring& baseName)
{
    std::string sql = "SELECT COUNT(*) AS cnt, COALESCE(MAX(captured_at_ms), 0) AS newest "
        "FROM player_dino_snapshots WHERE steam_id64 = '" + s_mysql.Escape(ToNarrow(steamId64)) +
        "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) + "'";
    ETUM::mysql::ResultSet rs;
    DinoFolderSummary s;
    s.baseName = baseName;
    if (!s_mysql.Query(sql, &rs)) return s;
    auto cnt = rs.firstRow("cnt");
    auto newest = rs.firstRow("newest");
    if (cnt.has_value()) s.snapshotCount = (uint64_t)std::strtoull(cnt->c_str(), nullptr, 10);
    if (newest.has_value()) s.newestSnapshotEpochMs = (uint64_t)std::strtoull(newest->c_str(), nullptr, 10);
    return s;
}

// Ordered ascending, same as ListTimestampsIn's own file-mode contract
// (checked against its definition above — it sorts after the directory
// listing, oldest first).
std::vector<uint64_t> dbListSnapshotTimestamps(const std::wstring& steamId64, const std::wstring& baseName)
{
    // DISTINCT no longer strictly
    // needed — wide mode is one row per capture now, same as blob mode —
    // but harmless to leave, so left as-is rather than touched for its
    // own sake.
    const char* table = UseWideSnapshots() ? "player_dino_snapshot_fields" : "player_dino_snapshots";
    std::string sql = "SELECT DISTINCT captured_at_ms FROM " + std::string(table) + " WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
        "' ORDER BY captured_at_ms ASC";
    ETUM::mysql::ResultSet rs;
    std::vector<uint64_t> out;
    if (!s_mysql.Query(sql, &rs)) return out;
    size_t col = ColumnIndex(rs, "captured_at_ms");
    if (col == SIZE_MAX) return out;
    for (const auto& row : rs.rows())
        if (col < row.size() && row[col].has_value())
            out.push_back((uint64_t)std::strtoull(row[col]->c_str(), nullptr, 10));
    return out;
}

// Exact round-trip lookup by the same epoch value ListSnapshotTimestamps
// returned — see captured_at_ms's own schema.sql comment for why this is
// a BIGINT equality match rather than a DATETIME one.
std::string dbReadSnapshotJsonByEpoch(const std::wstring& steamId64, const std::wstring& baseName, uint64_t epochMs)
{
    if (UseWideSnapshots()) {
        std::string sql = "SELECT * FROM player_dino_snapshot_fields WHERE steam_id64 = '" +
            s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
            "' AND captured_at_ms = " + std::to_string(epochMs) + " LIMIT 1";
        ETUM::mysql::ResultSet rows;
        if (!s_mysql.Query(sql, &rows)) return {};
        return RebuildSnapshotJsonFromWideRow(rows);
    }

    std::string sql = "SELECT snapshot_json FROM player_dino_snapshots WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
        "' AND captured_at_ms = " + std::to_string(epochMs) + " LIMIT 1";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return {};
    return rs.firstRow("snapshot_json").value_or(std::string{});
}

bool dbLifeExists(const std::wstring& steamId64, const std::wstring& baseName, const char* state)
{
    std::string sql = "SELECT 1 FROM player_dino_lives WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
        "' AND state = '" + state + "' LIMIT 1";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return false;
    return !rs.empty();
}

// Used by LoadStoredDino's DB path — mirrors the file path's
// `meta.erase(storedBaseName); Save...MetaMap(...)`, which drops customName
// too (not just isAdminGift) on load, same behavior preserved here rather
// than "improved" on quietly. NOTE: DeleteStoredDino's DB path does NOT
// need this or any other meta write — see that function's own comment for
// why a single unified player_dino_meta row makes its file-mode
// customName-copy dance unnecessary in DB mode.
bool dbDeleteMetaRow(const std::wstring& steamId64, const std::wstring& baseName)
{
    ETUM::mysql::PreparedStatement st(s_mysql);
    if (!st.Prepare("DELETE FROM player_dino_meta WHERE steam_id64 = ? AND base_name = ?")) {
        LOG_WARN("[DinoFolders] dbDeleteMetaRow prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(ToNarrow(steamId64));
    st.BindString(ToNarrow(baseName));
    if (!st.Execute()) {
        LOG_WARN("[DinoFolders] dbDeleteMetaRow execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// Newest snapshot_json for a base_name — replaces both
// ReadDeadDinoSummaryJson/ReadStoredDinoSummaryJson (the flat lookup
// files) AND "read the folder's own newest file" (used by
// MarkDeadByBaseNameWithNewestSnapshot below) — the life's CURRENT state
// isn't needed to answer this, the newest capture is the newest capture
// regardless of what state the life is in right now.
// The other central choke point — ReadDeadDinoSummaryJson/
// ReadStoredDinoSummaryJson/ListMyDeadDinos/ListMyStoredDinos/
// MarkDeadByBaseNameWithNewestSnapshot/the two displacement checks in
// LoadStoredDino/RestoreDeadDino all call this, so branching here alone
// covers every one of them for wide mode too.
std::string dbNewestSnapshotJson(const std::wstring& steamId64, const std::wstring& baseName)
{
    if (UseWideSnapshots()) {
        // One row per capture now, so this is a single query — no more
        // "find the newest timestamp, then fetch its rows" two-step.
        std::string sql = "SELECT * FROM player_dino_snapshot_fields WHERE steam_id64 = '" +
            s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
            "' ORDER BY captured_at_ms DESC LIMIT 1";
        ETUM::mysql::ResultSet rows;
        if (!s_mysql.Query(sql, &rows)) return {};
        return RebuildSnapshotJsonFromWideRow(rows);
    }

    std::string sql = "SELECT snapshot_json FROM player_dino_snapshots WHERE steam_id64 = '" +
        s_mysql.Escape(ToNarrow(steamId64)) + "' AND base_name = '" + s_mysql.Escape(ToNarrow(baseName)) +
        "' ORDER BY captured_at_ms DESC LIMIT 1";
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query(sql, &rs)) return {};
    auto v = rs.firstRow("snapshot_json");
    return v.value_or(std::string{});
}

// species is extracted from each dead_dinos\<base>.json's own classPath
// field via ExtractSpeciesName (see ListMyDeadDinos below) — NOT from
// splitting baseName, which would carry the same "species could
// legitimately contain an underscore" ambiguity ExtractSpeciesName itself
// already exists to avoid (see that function's own definition, now
// below the end of this anonymous namespace — see mod_dino_folders.h's
// own declaration for why it moved).

std::wstring SanitizeSegment(const std::wstring& in)
{
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*' || c < 0x20)
            continue;
        out.push_back(c);
    }
    return out.empty() ? L"Unknown" : out;
}

uint64_t DirTotalBytes(const fs::path& dir)
{
    uint64_t total = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code fec;
        if (entry.is_regular_file(fec)) total += entry.file_size(fec);
    }
    return total;
}

uint64_t FileCount(const fs::path& dir)
{
    uint64_t n = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code fec;
        if (entry.is_regular_file(fec)) ++n;
    }
    return n;
}

std::vector<uint64_t> ListTimestampsIn(const fs::path& dir)
{
    std::vector<uint64_t> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code fec;
        if (!entry.is_regular_file(fec)) continue;
        try {
            out.push_back(std::stoull(entry.path().stem().wstring()));
        } catch (...) { /* not a timestamp-named file — skip */ }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string ReadFileRaw(const fs::path& file)
{
    std::ifstream f(file, std::ios::binary);
    if (!f.is_open()) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void WriteFileRaw(const fs::path& file, const std::string& content)
{
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    if (f.is_open()) f << content;
    else LOG_WARN("[DinoFolders] Failed to write %ls", file.wstring().c_str());
}

// ── Dead-dino player metadata (custom names + favorites) ────────────────
// Below ReadFileRaw/WriteFileRaw specifically (not just "somewhere in the
// anonymous namespace") — anonymous-namespace membership makes a name
// visible file-wide AFTER the namespace closes, but doesn't change ordinary
// C++ within-namespace ordering: a name still has to be declared/defined
// before its first use in the same translation unit. An earlier version of
// this section sat above ReadFileRaw/WriteFileRaw and failed to compile
// (C3861 'identifier not found') for exactly that reason.
std::unordered_map<std::wstring, DeadDinoMeta> LoadDeadDinoMetaMap(const std::wstring& steamId64)
{
    std::unordered_map<std::wstring, DeadDinoMeta> out;
    std::string text = ReadFileRaw(fs::path(DeadDinoMetaPath(steamId64)));
    if (text.empty()) return out; // no file yet — every dino defaults to "never customized"

    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(text, root) || !root.isArray()) {
        LOG_WARN("[DinoFolders] dead_dinos_meta.json for a player failed to parse — treating as "
            "empty (any existing custom names/favorites for this player are inert until the file "
            "is next written, NOT deleted — this only affects the in-memory view this call returns)");
        return out;
    }
    for (const auto& entry : root.arrVal) {
        std::wstring baseName = ToWide(entry.str("baseName"));
        if (baseName.empty()) continue;
        DeadDinoMeta meta;
        meta.customName = ToWide(entry.str("customName"));
        meta.favorited = entry.bl("favorited", false);
        out[baseName] = meta;
    }
    return out;
}

void SaveDeadDinoMetaMap(const std::wstring& steamId64,
    const std::unordered_map<std::wstring, DeadDinoMeta>& meta)
{
    std::string json = "[";
    bool first = true;
    for (const auto& [baseName, m] : meta) {
        // Entries with neither a custom name nor a favorite flag are just
        // dropped rather than written as an all-default row — keeps the
        // file empty for a player who's never touched this feature, per
        // this struct's own header comment.
        if (m.customName.empty() && !m.favorited) continue;
        if (!first) json += ",";
        first = false;
        json += "{\"baseName\":\"" + ETUM::companion::json::JsonEscape(ToNarrow(baseName)) + "\","
            "\"customName\":\"" + ETUM::companion::json::JsonEscape(ToNarrow(m.customName)) + "\","
            "\"favorited\":" + (m.favorited ? "true" : "false") + "}";
    }
    json += "]";
    WriteFileRaw(fs::path(DeadDinoMetaPath(steamId64)), json);
}

// ── Stored-dino player metadata (custom names only — see StoredDinoMeta's
// own header comment for why no favorited field here) ───────────────────
std::unordered_map<std::wstring, StoredDinoMeta> LoadStoredDinoMetaMap(const std::wstring& steamId64)
{
    std::unordered_map<std::wstring, StoredDinoMeta> out;
    std::string text = ReadFileRaw(fs::path(StoredDinoMetaPath(steamId64)));
    if (text.empty()) return out;

    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(text, root) || !root.isArray()) {
        LOG_WARN("[DinoFolders] stored_dinos_meta.json for a player failed to parse — treating as "
            "empty (any existing custom names for this player are inert until the file is next "
            "written, NOT deleted — this only affects the in-memory view this call returns)");
        return out;
    }
    for (const auto& entry : root.arrVal) {
        std::wstring baseName = ToWide(entry.str("baseName"));
        if (baseName.empty()) continue;
        StoredDinoMeta meta;
        meta.customName  = ToWide(entry.str("customName"));
        meta.isAdminGift = entry.bl("isAdminGift", false);
        out[baseName] = meta;
    }
    return out;
}

void SaveStoredDinoMetaMap(const std::wstring& steamId64,
    const std::unordered_map<std::wstring, StoredDinoMeta>& meta)
{
    std::string json = "[";
    bool first = true;
    for (const auto& [baseName, m] : meta) {
        // The condition was `customName.empty()` alone, which would
        // have silently dropped an admin gift that was never renamed — the
        // flag would round-trip to nothing and the dino would start
        // counting against the player's cap on the next read.
        if (m.customName.empty() && !m.isAdminGift) continue; // nothing to record
        if (!first) json += ",";
        first = false;
        json += "{\"baseName\":\"" + ETUM::companion::json::JsonEscape(ToNarrow(baseName)) + "\","
            "\"customName\":\"" + ETUM::companion::json::JsonEscape(ToNarrow(m.customName)) + "\","
            "\"isAdminGift\":" + std::string(m.isAdminGift ? "true" : "false") + "}";
    }
    json += "]";
    WriteFileRaw(fs::path(StoredDinoMetaPath(steamId64)), json);
}

// Renames src -> dst. fs::rename() is the fast path (same-volume atomic
// move, and both live under the same dino_snapshots\ dir here so this
// should always succeed); falls back to copy+remove so a transition never
// silently loses data even if rename() doesn't work for some reason.
void RenameInPlace(const fs::path& src, const fs::path& dst)
{
    std::error_code ec;
    fs::rename(src, dst, ec);
    if (!ec) return;

    LOG_DIAG("[DinoFolders] rename() failed (%hs) — falling back to copy+remove for %ls -> %ls",
        ec.message().c_str(), src.wstring().c_str(), dst.wstring().c_str());
    std::error_code cec;
    fs::create_directories(dst, cec);
    for (auto& entry : fs::directory_iterator(src, cec)) {
        std::error_code fec;
        if (entry.is_regular_file(fec))
            fs::copy_file(entry.path(), dst / entry.path().filename(), fs::copy_options::overwrite_existing, fec);
    }
    fs::remove_all(src, cec);
}

// Reads "growth" out of a raw snapshot JSON string — it's a top-level
// flat field (not nested), so the existing single-level FlatObject
// parser (mod_companion_json.h) handles it without needing a full
// recursive JSON parser. Returns -1.0 (sentinel "unknown") on any parse
// failure — callers treat unknown the same as "below threshold" (see
// LoadStoredDino, benefit of the doubt for a dino with no readable data).
double ReadGrowthFromJson(const std::string& jsonText)
{
    json::FlatObject obj;
    if (!json::ParseFlatObject(jsonText, obj)) return -1.0;
    return json::GetNumber(obj, "growth", -1.0);
}

std::vector<DinoFolderSummary> ListSuffixedFolders(const std::wstring& steamId64, const wchar_t* suffix)
{
    std::vector<DinoFolderSummary> out;
    std::wstring suffixStr = std::wstring(L"_") + suffix;
    fs::path root = fs::path(SnapshotsRoot(steamId64));
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;

    for (auto& entry : fs::directory_iterator(root, ec)) {
        std::error_code dec;
        if (!entry.is_directory(dec)) continue;
        std::wstring name = entry.path().filename().wstring();
        if (name.size() <= suffixStr.size()) continue;
        if (name.compare(name.size() - suffixStr.size(), suffixStr.size(), suffixStr) != 0) continue;

        DinoFolderSummary s;
        s.baseName = name.substr(0, name.size() - suffixStr.size());
        auto timestamps = ListTimestampsIn(entry.path());
        s.snapshotCount = timestamps.size();
        s.newestSnapshotEpochMs = timestamps.empty() ? 0 : timestamps.back();
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const DinoFolderSummary& a, const DinoFolderSummary& b) {
        return a.newestSnapshotEpochMs > b.newestSnapshotEpochMs; // newest first
    });
    return out;
}

bool ResolveCategorySuffix(const std::wstring& category, const wchar_t*& outSuffix)
{
    if (category == L"active") { outSuffix = L"active"; return true; }
    if (category == L"dead")   { outSuffix = L"dead";   return true; }
    if (category == L"stored"){ outSuffix = L"stored"; return true; }
    return false;
}

// Shared cap enforcement across every "*_dead" folder under
// dino_snapshots\ for one player — oldest FOLDER evicted first (see
// header). Also removes the matching dead_dinos\<base>.json lookup
// file for anything evicted, so stale lookup entries don't outlive their
// full-history folder.
void EnforceDeadCapShared(const std::wstring& steamId64)
{
    // No-op on the MySQL path — see
    // EnforceActiveCap's own comment above.
    if (useMysql()) return;

    fs::path root = fs::path(SnapshotsRoot(steamId64));
    std::error_code ec;
    if (!fs::exists(root, ec)) return;

    struct FolderInfo { fs::path path; std::wstring baseName; fs::file_time_type mtime; uint64_t fileCount; uint64_t byteSize; };
    std::vector<FolderInfo> folders;
    uint64_t totalCount = 0, totalBytes = 0;
    const std::wstring suffix = L"_dead";

    for (auto& entry : fs::directory_iterator(root, ec)) {
        std::error_code dec;
        if (!entry.is_directory(dec)) continue;
        std::wstring name = entry.path().filename().wstring();
        if (name.size() <= suffix.size()) continue;
        if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;

        uint64_t fc = FileCount(entry.path());
        uint64_t bs = DirTotalBytes(entry.path());
        std::error_code mtec;
        folders.push_back({ entry.path(), name.substr(0, name.size() - suffix.size()),
            fs::last_write_time(entry.path(), mtec), fc, bs });
        totalCount += fc;
        totalBytes += bs;
    }

    // Oldest-death-first — folder mtime reflects when it was renamed here
    // (i.e. when the dino died/was displaced-and-counted-as-dying).
    std::sort(folders.begin(), folders.end(),
        [](const FolderInfo& a, const FolderInfo& b) { return a.mtime < b.mtime; });

    // [Dead Dinos favoriting] Favorited dinos are still counted toward
    // totalCount/totalBytes above (favoriting doesn't grant extra space,
    // just protection from eviction) but are SKIPPED as eviction
    // candidates below, even when they're the oldest — per the project's
    // explicit "favoriting prevents auto-wipe" request. Loaded once here,
    // not per-candidate, since this can run on every death.
    auto meta = LoadDeadDinoMetaMap(steamId64);
    auto isFavorited = [&](const std::wstring& baseName) {
        auto it = meta.find(baseName);
        return it != meta.end() && it->second.favorited;
    };

    const auto& cfg = ETUM::companion::g_companionCfg;
    size_t idx = 0;
    while (idx < folders.size() &&
           (totalCount > cfg.dinoDeadSnapshotCapCount || totalBytes > cfg.dinoDeadSnapshotCapBytes))
    {
        if (isFavorited(folders[idx].baseName)) { ++idx; continue; }
        std::error_code rmec;
        if (fs::remove_all(folders[idx].path, rmec)) {
            totalCount = (totalCount > folders[idx].fileCount) ? totalCount - folders[idx].fileCount : 0;
            totalBytes = (totalBytes > folders[idx].byteSize) ? totalBytes - folders[idx].byteSize : 0;
            std::error_code lookupEc;
            fs::remove(fs::path(DeadLookupRoot(steamId64)) / (folders[idx].baseName + L".json"), lookupEc);
        }
        ++idx;
    }
}

// Shared rename-to-dead + lookup-write + cap-enforce, factored out so
// both MarkCurrentDinoDead (reads baseName from s_active) and
// LoadStoredDino's displacement branch (already has an explicit
// baseName, doesn't touch s_active for it) can use the same logic
// without either one having to fake the other's calling convention.
void DoMarkDeadByBaseName(const std::wstring& steamId64, const std::wstring& baseName,
    const std::string& lastSnapshotJson)
{
    if (useMysql()) {
        // lastSnapshotJson isn't written anywhere separately here — unlike
        // the file path's dead_dinos\<base>.json, the DB has no flat
        // "summary" row to write; dbNewestSnapshotJson (used by
        // ReadDeadDinoSummaryJson) already answers "what was the newest
        // capture" from player_dino_snapshots directly. All this needs to
        // do is flip the life's state.
        if (!dbUpdateLifeState(steamId64, baseName, "active", "dead")) {
            LOG_WARN("[DinoFolders] dbUpdateLifeState(active->dead) found no matching active life "
                "for %ls base %ls — may have already transitioned.", steamId64.c_str(), baseName.c_str());
        }
        EnforceDeadCapShared(steamId64); // no-op on this path, called for symmetry with the file path
        return;
    }
    RenameInPlace(FolderPath(steamId64, baseName, L"active"), FolderPath(steamId64, baseName, L"dead"));
    WriteFileRaw(fs::path(DeadLookupRoot(steamId64)) / (baseName + L".json"), lastSnapshotJson);
    EnforceDeadCapShared(steamId64);
}

// Same, but recovers the last snapshot from the folder itself.
//
// The identity-change path has no snapshot in hand: it notices the previous
// dino is gone only when the NEXT one's data arrives, so the JSON it holds
// describes the wrong animal. Writing that into dead_dinos\ would record a
// Galli's stats under the Rex that died. Reading the folder's own newest
// file gets the last thing actually captured from the dino that died.
void MarkDeadByBaseNameWithNewestSnapshot(const std::wstring& steamId64, const std::wstring& baseName)
{
    // DB path: the newest row IS the
    // last real capture, same "read what's actually there" logic as the
    // file path below, just via dbNewestSnapshotJson instead of reading
    // the folder's own newest file. DoMarkDeadByBaseName's DB branch
    // doesn't actually consume lastSnapshotJson (see its own comment),
    // so this lookup is mostly for the warning-log parity below, but kept
    // for a future summary-column need without a second code path to add.
    if (useMysql()) {
        std::string lastJson = dbNewestSnapshotJson(steamId64, baseName);
        if (lastJson.empty())
            LOG_WARN("[DinoFolders] %ls has no captures to record as its final state — marking it "
                "dead anyway.", baseName.c_str());
        DoMarkDeadByBaseName(steamId64, baseName, lastJson);
        return;
    }

    const fs::path activeDir = FolderPath(steamId64, baseName, L"active");
    const auto timestamps = ListTimestampsIn(activeDir);

    std::string lastJson;
    if (!timestamps.empty())
        lastJson = ReadFileRaw(activeDir / (std::to_wstring(timestamps.back()) + L".json"));
    else
        LOG_WARN("[DinoFolders] %ls has no snapshots to record as its final state — marking it "
            "dead with an empty entry rather than leaving it active.", baseName.c_str());

    DoMarkDeadByBaseName(steamId64, baseName, lastJson);
}

} // anonymous namespace

// Moved out of the
// anonymous namespace above (see mod_dino_folders.h's own declaration
// for the full reasoning) — MUST stay above MakeDinoBaseName below,
// which calls it, for the same "declared/defined before first use in
// this translation unit" reason as LoadDeadDinoMetaMap's own placement
// comment further up this file. ToWide (anonymous-namespace, just
// above) remains callable from here: an unnamed namespace's members are
// looked up as if declared directly in this enclosing namespace, so its
// having internal linkage doesn't block ordinary unqualified lookup —
// only external linkage from this file is what genuinely required the move.
std::wstring ExtractSpeciesName(const std::string& classPathA)
{
    size_t lastSlash = classPathA.find_last_of('/');
    if (lastSlash == std::string::npos) return L"UnknownSpecies";
    std::string withoutLeaf = classPathA.substr(0, lastSlash);
    size_t secondLastSlash = withoutLeaf.find_last_of('/');
    std::string species = (secondLastSlash == std::string::npos)
        ? withoutLeaf : withoutLeaf.substr(secondLastSlash + 1);
    return species.empty() ? L"UnknownSpecies" : ToWide(species);
}

std::wstring MakeDinoBaseName(const std::string& classPathA, uint64_t spawnWallClockMs)
{
    return SanitizeSegment(ExtractSpeciesName(classPathA)) + L"_" + FormatSpawnDate(spawnWallClockMs);
}


// ── Snapshot key ─────────────────────────────────────────────────────────
// See mod_dino_folders.h for why an address and a timestamp aren't enough.

constexpr const wchar_t* kSnapshotKeyFile = L"snapshotkey";

std::wstring MakeSnapshotKey(const std::wstring& steamId64, const std::string& classPathA,
                             uint64_t spawnWallClockMs)
{
    // The random component is the whole point of minting our own key rather
    // than deriving one from game data: two dinos genuinely can share every
    // other input (same player, same species, same second), and a key that
    // collides is worse than no key at all — it would merge two dinos'
    // histories silently.
    static std::mt19937_64 rng{ std::random_device{}() };
    const uint64_t nonce = std::uniform_int_distribution<uint64_t>(1000000000ull, 9999999999ull)(rng);

    std::wstring seed = steamId64;
    seed += L"|" + ExtractSpeciesName(classPathA);
    seed += L"|" + std::to_wstring(spawnWallClockMs);
    seed += L"|" + std::to_wstring(nonce);

    // FNV-1a. Not cryptographic and doesn't need to be — this is a
    // collision-resistant label, not a secret. Nothing is authorised by it.
    uint64_t h = 1469598103934665603ull;
    for (wchar_t c : seed) {
        h ^= (uint64_t)c;
        h *= 1099511628211ull;
    }

    wchar_t buf[32];
    swprintf_s(buf, L"%016llX%010llu", (unsigned long long)h, (unsigned long long)nonce);
    return buf;
}

void WriteSnapshotKey(const std::wstring& steamId64, const std::wstring& baseName,
                      const wchar_t* stateSuffix, const std::wstring& key)
{
    if (key.empty()) return;
    if (useMysql()) { dbWriteSnapshotKeyForLife(steamId64, baseName, key); return; }
    const std::string narrow(key.begin(), key.end());
    WriteFileRaw(FolderPath(steamId64, baseName, stateSuffix) / kSnapshotKeyFile, narrow);
}

std::wstring ReadSnapshotKey(const std::wstring& steamId64, const std::wstring& baseName,
                             const wchar_t* stateSuffix)
{
    if (useMysql()) return dbReadSnapshotKeyForLife(steamId64, baseName);
    const std::string raw = ReadFileRaw(FolderPath(steamId64, baseName, stateSuffix) / kSnapshotKeyFile);
    if (raw.empty()) return std::wstring();

    // Trim — a hand-edited file will have a trailing newline and a key that
    // silently doesn't match because of it would be maddening to diagnose.
    size_t end = raw.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) return std::wstring();
    const std::string trimmed = raw.substr(0, end + 1);
    return std::wstring(trimmed.begin(), trimmed.end());
}

std::wstring FindAdoptableActiveFolder(const std::wstring& steamId64, const std::string& classPathA)
{
    const std::wstring species = SanitizeSegment(ExtractSpeciesName(classPathA));

    if (useMysql()) return dbFindAdoptableActiveLife(steamId64, species);

    std::wstring best;
    uint64_t bestNewest = 0;
    for (const auto& f : ListSuffixedFolders(steamId64, L"active")) {
        // Species must match: adopting a Rex folder for a Cerato would
        // merge two different dinos' histories, which is the exact failure
        // the key exists to prevent.
        if (f.baseName.rfind(species + L"_", 0) != 0) continue;

        // A folder with no key predates this scheme. Adopt it anyway and
        // let the caller give it one — refusing would strand every dino
        // that existed before the upgrade in a permanent new-identity loop.
        if (f.newestSnapshotEpochMs >= bestNewest) {
            bestNewest = f.newestSnapshotEpochMs;
            best = f.baseName;
        }
    }
    return best;
}

std::wstring GetOrCreateActiveDinoFolder(const std::wstring& steamId64, uintptr_t characterPtr,
    const std::string& classPathA, uint64_t nowWallClockMs, double growth)
{
    const std::wstring species = SanitizeSegment(ExtractSpeciesName(classPathA));

    std::unique_lock<std::mutex> lk(s_activeMtx);
    auto it = s_active.find(steamId64);
    if (it != s_active.end() && it->second.characterPtr == characterPtr) {
        // Same pointer — but is it the same ANIMAL? Check the two things
        // that cannot change within one life.
        const bool speciesChanged =
            !it->second.species.empty() && !species.empty() && it->second.species != species;
        const bool growthCollapsed =
            it->second.growth >= 0.0 && growth >= 0.0 &&
            (it->second.growth - growth) > ETUM::companion::g_companionCfg.dinoIdentityGrowthDropThreshold;

        if (!speciesChanged && !growthCollapsed) {
            // Genuinely the same life. Keep the freshest growth so the
            // comparison tracks upward progress rather than drifting
            // against a stale first reading.
            if (growth >= 0.0) it->second.growth = growth;
            if (it->second.species.empty()) it->second.species = species;
            return it->second.baseName + L"_active";
        }

        const std::wstring oldBase = it->second.baseName;
        LOG_DIAG("[DinoFolders] Identity change on the SAME pawn pointer for %ls (0x%llX): "
            "%ls@%.3f -> %ls@%.3f. Treating the previous dino as dead — a pointer freed on "
            "death can be reused by the respawn, so this is the only signal that a new life "
            "began.",
            steamId64.c_str(), (unsigned long long)characterPtr,
            it->second.species.c_str(), it->second.growth, species.c_str(), growth);

        s_active.erase(it);

        // DoMarkDeadByBaseName takes the same lock. Release first rather
        // than reaching for a recursive mutex — the entry is already gone,
        // so nothing else can claim this dino in the gap.
        lk.unlock();
        MarkDeadByBaseNameWithNewestSnapshot(steamId64, oldBase);
        lk.lock();
    }

    // Consume a pending restore BEFORE falling through to
    // "new life" — the folder was already renamed to "_active" on disk by
    // the restore handler, we're just now learning the real characterPtr
    // for the first time. See s_pendingRestore's own comment above —
    // UPDATE: now validated (species match + age) before being trusted,
    // not blindly applied to whatever character happens to be observed.
    auto pendingIt = s_pendingRestore.find(steamId64);
    if (pendingIt != s_pendingRestore.end()) {
        std::wstring baseName = pendingIt->second.baseName;
        ULONGLONG ageMs = GetTickCount64() - pendingIt->second.setAtTickMs;
        s_pendingRestore.erase(pendingIt); // consumed either way — resolved one way or the other, never left for a THIRD poll to also see

        std::wstring expectedSpecies = SanitizeSegment(ExtractSpeciesName(classPathA));
        bool speciesMatches = !expectedSpecies.empty() && baseName.size() > expectedSpecies.size() + 1 &&
            baseName.compare(0, expectedSpecies.size(), expectedSpecies) == 0 &&
            baseName[expectedSpecies.size()] == L'_';

        if (speciesMatches && ageMs <= kMaxPendingRestoreAgeMs) {
            s_active[steamId64] = { baseName, characterPtr };
            LOG_DIAG("[DinoFolders] First poll after admin restore for %ls — resuming folder %ls "
                "(characterPtr now known: 0x%llX) instead of starting a new life.",
                steamId64.c_str(), baseName.c_str(), (unsigned long long)characterPtr);
            return baseName + L"_active";
        }

        LOG_WARN("[DinoFolders] Discarding a stale/mismatched pending-restore marker for %ls — expected "
            "species '%ls' (from baseName '%ls', age=%llums), but the live characterPtr observed is "
            "species '%ls'. This means a different, unrelated life happened before the restored dino's "
            "own first poll ever fired — starting a fresh active folder for THIS life instead of wrongly "
            "resuming the old one.",
            steamId64.c_str(), baseName.substr(0, baseName.find(L'_')).c_str(), baseName.c_str(),
            (unsigned long long)ageMs, expectedSpecies.c_str());
        // fall through to "new life" below
    }

    // [Snapshot key] Before minting a new identity, see whether this
    // player already has an "_active" folder of this species to adopt.
    //
    // s_active is in-memory only, so a relog or a server restart loses it
    // and every returning dino looked brand new — a fresh folder and a
    // fresh snapshot lineage every session. The folder on disk survives
    // both, so it is the durable half of the identity, and adopting it is
    // what stops "a new snapshot for the same trex every day".
    //
    // Species-gated: adopting across species would merge two dinos'
    // histories, which is the one outcome worse than a duplicate folder.
    if (s_active.find(steamId64) == s_active.end()) {
        std::wstring adopt = FindAdoptableActiveFolder(steamId64, classPathA);
        if (!adopt.empty()) {
            s_active[steamId64] = { adopt, characterPtr, species, growth };

            // Folders created before keys existed get one now, so the
            // upgrade is self-healing rather than needing a migration pass.
            // (DB path: every life gets a key at INSERT time — see
            // dbInsertLife — so this self-heal branch is file-mode-only,
            // but ReadSnapshotKey/WriteSnapshotKey below already route to
            // the DB read/write when useMysql() is true, so it stays
            // correct either way, just never actually empty on the DB side.)
            if (ReadSnapshotKey(steamId64, adopt, L"active").empty()) {
                std::wstring key = MakeSnapshotKey(steamId64, classPathA, nowWallClockMs);
                WriteSnapshotKey(steamId64, adopt, L"active", key);
                LOG_BASIC("[DinoFolders] Adopted pre-existing active folder %ls for %ls and gave it "
                    "a snapshot key (%ls).", adopt.c_str(), steamId64.c_str(), key.c_str());
            } else {
                LOG_BASIC("[DinoFolders] Adopted pre-existing active folder %ls for %ls "
                    "(key %ls) instead of starting a new life.",
                    adopt.c_str(), steamId64.c_str(),
                    ReadSnapshotKey(steamId64, adopt, L"active").c_str());
            }
            return adopt + L"_active";
        }
    }

    // New life — see header for why a different characterPtr than
    // last tracked can legitimately happen without us catching a death
    // transition first.
    std::wstring baseName = MakeDinoBaseName(classPathA, nowWallClockMs);
    s_active[steamId64] = { baseName, characterPtr, species, growth };

    // Minted once, at creation, and never again for this dino. It rides
    // with the life from here on, so every later state transition carries
    // it without anything having to remember to move it.
    std::wstring key = MakeSnapshotKey(steamId64, classPathA, nowWallClockMs);

    if (useMysql()) {
        if (!dbInsertLife(steamId64, baseName, key)) {
            LOG_WARN("[DinoFolders] Failed to insert new dino life row for %ls (base %ls)",
                steamId64.c_str(), baseName.c_str());
        }
        LOG_BASIC("[DinoFolders] New life for %ls: %ls, snapshot key %ls.",
            steamId64.c_str(), baseName.c_str(), key.c_str());
        return baseName + L"_active";
    }

    std::error_code ec;
    fs::create_directories(FolderPath(steamId64, baseName, L"active"), ec);
    if (ec) {
        LOG_WARN("[DinoFolders] Failed to create active folder for %ls: %hs",
            steamId64.c_str(), ec.message().c_str());
    }
    WriteSnapshotKey(steamId64, baseName, L"active", key);
    LOG_BASIC("[DinoFolders] New life for %ls: folder %ls, snapshot key %ls.",
        steamId64.c_str(), baseName.c_str(), key.c_str());
    return baseName + L"_active";
}

// Called by RestoreDeadDino/LoadStoredDino instead of
// writing a characterPtr into s_active directly — see s_pendingRestore's
// comment for why.
void MarkPendingRestore(const std::wstring& steamId64, const std::wstring& baseName)
{
    std::lock_guard<std::mutex> lk(s_activeMtx);
    s_pendingRestore[steamId64] = { baseName, GetTickCount64() };
}


bool WriteActiveSnapshot(const std::wstring& steamId64, const std::wstring& activeFolderName,
    uint64_t capturedAtEpochMs, const std::string& snapshotJson)
{
    // activeFolderName is FULL (base + "_active") — strip the suffix once
    // here so every caller (including the DB path, which has no
    // folder-suffix concept) works from the same baseName.
    const std::wstring kActiveSuffix = L"_active";
    std::wstring baseName = activeFolderName;
    if (baseName.size() > kActiveSuffix.size() &&
        baseName.compare(baseName.size() - kActiveSuffix.size(), kActiveSuffix.size(), kActiveSuffix) == 0)
        baseName = baseName.substr(0, baseName.size() - kActiveSuffix.size());

    if (useMysql()) {
        if (!dbInsertSnapshot(steamId64, baseName, capturedAtEpochMs, snapshotJson)) {
            LOG_WARN("[DinoFolders] WriteActiveSnapshot: dbInsertSnapshot failed for %ls base %ls",
                steamId64.c_str(), baseName.c_str());
            return false;
        }
        return true;
    }

    fs::path filePath = FolderPath(steamId64, baseName, L"active") / (std::to_wstring(capturedAtEpochMs) + L".json");
    std::error_code ec;
    fs::create_directories(filePath.parent_path(), ec);
    std::ofstream f(filePath, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        LOG_WARN("[DinoFolders] WriteActiveSnapshot: failed to open %ls for write", filePath.c_str());
        return false;
    }
    f << snapshotJson;
    return true;
}

void EnforceActiveCap(const std::wstring& steamId64, const std::wstring& activeFolderName)
{
    // Caps are a raw-file-storage
    // concern only, as specified — a no-op on the
    // MySQL path, which keeps full uncapped history.
    if (useMysql()) return;

    fs::path dir = fs::path(SnapshotsRoot(steamId64)) / activeFolderName;
    auto timestamps = ListTimestampsIn(dir); // oldest first
    uint64_t count = timestamps.size();
    uint64_t bytes = DirTotalBytes(dir);

    const auto& cfg = ETUM::companion::g_companionCfg;
    size_t idx = 0;
    while (idx < timestamps.size() &&
           (count > cfg.dinoActiveSnapshotCapCount || bytes > cfg.dinoActiveSnapshotCapBytes))
    {
        fs::path victim = dir / (std::to_wstring(timestamps[idx]) + L".json");
        std::error_code szec, rmec;
        uint64_t victimSize = fs::file_size(victim, szec);
        if (fs::remove(victim, rmec)) {
            --count;
            bytes = (bytes > victimSize) ? bytes - victimSize : 0;
        }
        ++idx;
    }
}

void MarkCurrentDinoDead(const std::wstring& steamId64, const std::string& lastSnapshotJson)
{
    std::wstring baseName;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it == s_active.end()) {
            LOG_DIAG("[DinoFolders] MarkCurrentDinoDead: no active dino tracked for %ls — nothing to do.",
                steamId64.c_str());
            return;
        }
        baseName = it->second.baseName;
        s_active.erase(it);
    }
    DoMarkDeadByBaseName(steamId64, baseName, lastSnapshotJson);
}

void MarkCurrentDinoStored(const std::wstring& steamId64, const std::string& lastSnapshotJson)
{
    std::wstring baseName;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it == s_active.end()) {
            LOG_DIAG("[DinoFolders] MarkCurrentDinoStored: no active dino tracked for %ls.",
                steamId64.c_str());
            return;
        }
        baseName = it->second.baseName;
        s_active.erase(it);
    }

    // State transition first — same
    // "rename the folder" role either way.
    if (useMysql()) dbUpdateLifeState(steamId64, baseName, "active", "stored");
    else RenameInPlace(FolderPath(steamId64, baseName, L"active"), FolderPath(steamId64, baseName, L"stored"));

    // The snapshotkey moved with the life either way (DB: the life row
    // itself never lost it; file: the sidecar file moved with the rename
    // above). Mirror it into the summary JSON as well, so a snapshot that
    // is exported, copied or inspected on its own still says which dino it
    // belongs to rather than relying on being read in place.
    //
    // Into a local copy: lastSnapshotJson is a const reference and the
    // caller's string is not ours to rewrite.
    std::string jsonOut = lastSnapshotJson;
    {
        const std::wstring key = ReadSnapshotKey(steamId64, baseName, L"stored"); // already useMysql()-routed
        if (!key.empty() && !jsonOut.empty()) {
            const std::string keyA(key.begin(), key.end());
            const size_t lastBrace = jsonOut.find_last_of('}');
            if (lastBrace != std::string::npos) {
                jsonOut = jsonOut.substr(0, lastBrace) +
                    ",\"snapshotKey\":\"" + keyA + "\"}";
            }
        }
    }

    if (useMysql()) dbInsertSnapshot(steamId64, baseName, WallClockEpochMsLocal(), jsonOut);
    else WriteFileRaw(fs::path(StoredLookupRoot(steamId64)) / (baseName + L".json"), jsonOut);
}


// ── Temp store (store-and-load staging) ─────────────────────────────────
// See mod_dino_folders.h for why this state exists at all.

bool MarkCurrentDinoTempStored(const std::wstring& steamId64, const std::string& lastSnapshotJson)
{
    std::wstring baseName;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it == s_active.end()) {
            LOG_DIAG("[DinoFolders] MarkCurrentDinoTempStored: no active dino tracked for %ls.",
                steamId64.c_str());
            return false;
        }
        baseName = it->second.baseName;
        // Erasing here is the load-bearing part: LoadStoredDino displaces
        // whatever s_active holds, and marks it dead above the growth
        // threshold. With the entry gone it finds nothing to displace.
        s_active.erase(it);
    }

    // State transition — tempstore still
    // means exactly what it means on the file side here: this is a real
    // gameplay cap (purchased stored-dino slots), not a raw-storage cap, so
    // it's NOT one of the caps the project owner said to ignore for MySQL. A life
    // in state='tempstore' simply isn't counted by anything that counts
    // 'stored' lives (ListMyStoredDinos/CountStoredAgainstCap, next slice),
    // same protection the file version gets from not touching stored_dinos\
    // until promoted.
    if (useMysql()) dbUpdateLifeState(steamId64, baseName, "active", "tempstore");
    else RenameInPlace(FolderPath(steamId64, baseName, L"active"), FolderPath(steamId64, baseName, L"tempstore"));

    // The pending payload: file mode stores it inside the folder as its own
    // sidecar (not the stored_dinos\ lookup, so it doesn't count as
    // consuming a slot yet — see original comment). DB mode has no separate
    // "lookup" concept at all (ReadStoredDinoSummaryJson already just reads
    // the newest snapshot row) — inserting it as a normal snapshot row under
    // this base_name achieves the same "the data exists, tied to this life,
    // but the life isn't in state='stored' yet so nothing counts it" outcome.
    if (!lastSnapshotJson.empty()) {
        if (useMysql()) dbInsertSnapshot(steamId64, baseName, WallClockEpochMsLocal(), lastSnapshotJson);
        else WriteFileRaw(FolderPath(steamId64, baseName, L"tempstore") / L"pending_store.json", lastSnapshotJson);
    }

    LOG_DIAG("[DinoFolders] Temp-stored %ls for %ls (occupies no slot yet).",
        baseName.c_str(), steamId64.c_str());
    return true;
}

bool PromoteTempStore(const std::wstring& steamId64)
{
    if (useMysql()) {
        auto temps = dbListLifeBaseNames(steamId64, "tempstore");
        if (temps.empty()) return false;
        bool any = false;
        for (const auto& baseName : temps) {
            // No separate lookup write needed — the snapshot row inserted
            // by MarkCurrentDinoTempStored is already sitting under this
            // base_name; flipping the state is all "promote" means here.
            if (dbUpdateLifeState(steamId64, baseName, "tempstore", "stored")) {
                LOG_DIAG("[DinoFolders] Promoted temp store %ls to stored for %ls.",
                    baseName.c_str(), steamId64.c_str());
                any = true;
            }
        }
        return any;
    }

    auto temps = ListSuffixedFolders(steamId64, L"tempstore");
    if (temps.empty()) return false;

    bool any = false;
    for (const auto& t : temps) {
        fs::path tempDir = FolderPath(steamId64, t.baseName, L"tempstore");
        const std::string snapshot =
            ReadFileRaw(tempDir / L"pending_store.json");

        std::error_code rmec;
        fs::remove(tempDir / L"pending_store.json", rmec);

        RenameInPlace(tempDir, FolderPath(steamId64, t.baseName, L"stored"));
        WriteFileRaw(fs::path(StoredLookupRoot(steamId64)) / (t.baseName + L".json"), snapshot);

        LOG_DIAG("[DinoFolders] Promoted temp store %ls to stored for %ls.",
            t.baseName.c_str(), steamId64.c_str());
        any = true;
    }
    return any;
}

bool RollbackTempStore(const std::wstring& steamId64)
{
    if (useMysql()) {
        auto temps = dbListLifeBaseNames(steamId64, "tempstore");
        if (temps.empty()) return false;

        // Only one can be active again — restore the first, leave any rest
        // as orphaned tempstore for RecoverOrphanTempStores to catch next
        // time, same behavior the file path below has (see its own comment).
        const std::wstring& baseName = temps.front();
        if (!dbUpdateLifeState(steamId64, baseName, "tempstore", "active")) return false;
        {
            std::lock_guard<std::mutex> lk(s_activeMtx);
            s_active[steamId64] = { baseName, 0 };
        }
        LOG_DIAG("[DinoFolders] Rolled temp store %ls back to active for %ls.",
            baseName.c_str(), steamId64.c_str());
        return true;
    }

    auto temps = ListSuffixedFolders(steamId64, L"tempstore");
    if (temps.empty()) return false;

    // Only one can be active again, so if a crash somehow left several this
    // restores the first and promotes the rest rather than discarding them.
    bool restored = false;
    for (const auto& t : temps) {
        fs::path tempDir = FolderPath(steamId64, t.baseName, L"tempstore");
        if (!restored) {
            std::error_code rmec;
            fs::remove(tempDir / L"pending_store.json", rmec);
            RenameInPlace(tempDir, FolderPath(steamId64, t.baseName, L"active"));
            {
                std::lock_guard<std::mutex> lk(s_activeMtx);
                s_active[steamId64] = { t.baseName, 0 };
            }
            LOG_DIAG("[DinoFolders] Rolled temp store %ls back to active for %ls.",
                t.baseName.c_str(), steamId64.c_str());
            restored = true;
        }
    }
    return restored;
}

size_t RecoverOrphanTempStores(const std::wstring& steamId64)
{
    size_t count = 0;
    if (useMysql()) count = dbListLifeBaseNames(steamId64, "tempstore").size();
    else count = ListSuffixedFolders(steamId64, L"tempstore").size();
    if (count == 0) return 0;

    LOG_WARN("[DinoFolders] %zu orphaned temp store(s) for %ls — a store-and-load was "
        "interrupted. Promoting to stored; this may leave the player one over their "
        "slot cap until they load one.", count, steamId64.c_str());

    PromoteTempStore(steamId64);
    return count;
}

bool LoadStoredDino(const std::wstring& steamId64, const std::wstring& storedBaseName)
{
    if (useMysql()) {
        if (!dbLifeExists(steamId64, storedBaseName, "stored")) {
            LOG_WARN("[DinoFolders] LoadStoredDino: no stored life for %ls / %ls",
                steamId64.c_str(), storedBaseName.c_str());
            return false;
        }
    } else {
        fs::path storedDir = FolderPath(steamId64, storedBaseName, L"stored");
        std::error_code existsEc;
        if (!fs::exists(storedDir, existsEc)) {
            LOG_WARN("[DinoFolders] LoadStoredDino: no stored folder for %ls / %ls",
                steamId64.c_str(), storedBaseName.c_str());
            return false;
        }
    }

    // The next dinosaur this player spawns is a stored one, which the custom
    // "play a stored dino" task looks for.
    ETUM::custom_prime::NoteStorageLoad(steamId64);

    // ── Displacement ─────────────────────────────────
    std::wstring displacedBase;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it != s_active.end()) {
            displacedBase = it->second.baseName;
            s_active.erase(it);
        }
    }
    if (!displacedBase.empty()) {
        std::string newestJson;
        double growth = -1.0; // sentinel "unknown" — treated as below threshold, see header
        if (useMysql()) {
            newestJson = dbNewestSnapshotJson(steamId64, displacedBase);
            if (!newestJson.empty()) growth = ReadGrowthFromJson(newestJson);
        } else {
            fs::path activeDir = FolderPath(steamId64, displacedBase, L"active");
            auto timestamps = ListTimestampsIn(activeDir);
            if (!timestamps.empty()) {
                newestJson = ReadFileRaw(activeDir / (std::to_wstring(timestamps.back()) + L".json"));
                growth = ReadGrowthFromJson(newestJson);
            }
        }

        if (growth >= ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold) {
            LOG_BASIC("[DinoFolders] Displaced active dino %ls for %ls (growth=%.3f >= %.2f) — counted as dying.",
                displacedBase.c_str(), steamId64.c_str(), growth, ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold);
            DoMarkDeadByBaseName(steamId64, displacedBase, newestJson);
        } else {
            LOG_BASIC("[DinoFolders] Displaced active dino %ls for %ls (growth=%.3f < %.2f) — deleted, not counted as dying.",
                displacedBase.c_str(), steamId64.c_str(), growth, ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold);
            if (useMysql()) {
                dbDeleteLife(steamId64, displacedBase); // snapshots cascade, see schema.sql FK
            } else {
                std::error_code rmec;
                fs::remove_all(FolderPath(steamId64, displacedBase, L"active"), rmec);
            }
        }
    }

    // ── Reactivate the stored dino ──────────────────────────────────────
    if (useMysql()) {
        dbUpdateLifeState(steamId64, storedBaseName, "stored", "active");
        // Drop its meta row too — see dbDeleteMetaRow's own comment.
        dbDeleteMetaRow(steamId64, storedBaseName);
    } else {
        RenameInPlace(FolderPath(steamId64, storedBaseName, L"stored"), FolderPath(steamId64, storedBaseName, L"active"));
        std::error_code lookupEc;
        fs::remove(fs::path(StoredLookupRoot(steamId64)) / (storedBaseName + L".json"), lookupEc);

        // Drop its meta row too. Loading consumes the entry, so a leftover
        // isAdminGift flag would sit in the file forever and would re-tag any
        // future entry that happened to reuse the base name.
        auto meta = LoadStoredDinoMetaMap(steamId64);
        if (meta.erase(storedBaseName) > 0) SaveStoredDinoMetaMap(steamId64, meta);
    }

    MarkPendingRestore(steamId64, storedBaseName);
    return true;
}

// Dino Storage — "Delete" action, person's own spec: "deleting just marks
// it dead" Transitions a "_stored" folder directly to "_dead" — the
// mirror image of MarkCurrentDinoStored (which goes active->stored), but
// operating on an already-static stored dino rather than a live one, so
// there's no kill/live-apply step at all here, just the folder/lookup-file
// move (same RenameInPlace + flat-file move pattern LoadStoredDino/
// RestoreDeadDino already use) plus the same EnforceDeadCapShared pass
// every other new "death" already goes through. A custom name the player
// set via RENAME_STORED_DINO is carried over into dead_dinos_meta.json
// (favorited defaults false there — deleting doesn't imply the player
// wants it protected from the dead-dino auto-wipe) rather than lost.
// DB path's meta handling is simpler
// than the file path's customName-copy dance below, and deliberately so:
// player_dino_meta has ONE row per (steamId64, base_name) covering its
// whole life regardless of current state (see schema.sql's own comment on
// why — favorited/is_admin_gift are mutually exclusive by lifecycle stage
// anyway). A stored->dead transition doesn't touch that row at all, so
// customName is already sitting there correctly with nothing to copy —
// the file version only needs to copy it because dead_dinos_meta.json and
// stored_dinos_meta.json are two separate files with no shared row.
bool DeleteStoredDino(const std::wstring& steamId64, const std::wstring& baseName)
{
    if (useMysql()) {
        if (!dbLifeExists(steamId64, baseName, "stored")) {
            LOG_WARN("[DinoFolders] DeleteStoredDino: no stored life for %ls / %ls",
                steamId64.c_str(), baseName.c_str());
            return false;
        }
        dbUpdateLifeState(steamId64, baseName, "stored", "dead");
        EnforceDeadCapShared(steamId64); // no-op on this path, kept for symmetry
        return true;
    }

    fs::path storedDir = FolderPath(steamId64, baseName, L"stored");
    std::error_code existsEc;
    if (!fs::exists(storedDir, existsEc)) {
        LOG_WARN("[DinoFolders] DeleteStoredDino: no stored folder for %ls / %ls",
            steamId64.c_str(), baseName.c_str());
        return false;
    }

    std::string snapshotJson = ReadStoredDinoSummaryJson(steamId64, baseName);

    RenameInPlace(storedDir, FolderPath(steamId64, baseName, L"dead"));
    WriteFileRaw(fs::path(DeadLookupRoot(steamId64)) / (baseName + L".json"), snapshotJson);
    std::error_code lookupEc;
    fs::remove(fs::path(StoredLookupRoot(steamId64)) / (baseName + L".json"), lookupEc);

    auto storedMeta = LoadStoredDinoMetaMap(steamId64);
    auto metaIt = storedMeta.find(baseName);
    if (metaIt != storedMeta.end()) {
        if (!metaIt->second.customName.empty()) {
            auto deadMeta = LoadDeadDinoMetaMap(steamId64);
            deadMeta[baseName].customName = metaIt->second.customName;
            SaveDeadDinoMetaMap(steamId64, deadMeta);
        }
        storedMeta.erase(metaIt);
        SaveStoredDinoMetaMap(steamId64, storedMeta);
    }

    EnforceDeadCapShared(steamId64);
    return true;
}

// Sibling of LoadStoredDino above, for reactivating a
// "_dead" folder instead of a "_stored" one — same displacement policy,
// same s_active bookkeeping, only the source suffix/lookup-root differ.
// Factored to reuse RenameInPlace/DoMarkDeadByBaseName rather than
// duplicating LoadStoredDino's body wholesale.
bool RestoreDeadDino(const std::wstring& steamId64, const std::wstring& deadBaseName)
{
    if (useMysql()) {
        if (!dbLifeExists(steamId64, deadBaseName, "dead")) {
            LOG_WARN("[DinoFolders] RestoreDeadDino: no dead life for %ls / %ls",
                steamId64.c_str(), deadBaseName.c_str());
            return false;
        }
    } else {
        fs::path deadDir = FolderPath(steamId64, deadBaseName, L"dead");
        std::error_code existsEc;
        if (!fs::exists(deadDir, existsEc)) {
            LOG_WARN("[DinoFolders] RestoreDeadDino: no dead folder for %ls / %ls",
                steamId64.c_str(), deadBaseName.c_str());
            return false;
        }
    }

    // ── Displacement ──
    std::wstring displacedBase;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it != s_active.end()) {
            displacedBase = it->second.baseName;
            s_active.erase(it);
        }
    }
    if (!displacedBase.empty()) {
        std::string newestJson;
        double growth = -1.0;
        if (useMysql()) {
            newestJson = dbNewestSnapshotJson(steamId64, displacedBase);
            if (!newestJson.empty()) growth = ReadGrowthFromJson(newestJson);
        } else {
            fs::path activeDir = FolderPath(steamId64, displacedBase, L"active");
            auto timestamps = ListTimestampsIn(activeDir);
            if (!timestamps.empty()) {
                newestJson = ReadFileRaw(activeDir / (std::to_wstring(timestamps.back()) + L".json"));
                growth = ReadGrowthFromJson(newestJson);
            }
        }

        if (growth >= ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold) {
            LOG_BASIC("[DinoFolders] Displaced active dino %ls for %ls (growth=%.3f >= %.2f) — counted as dying.",
                displacedBase.c_str(), steamId64.c_str(), growth, ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold);
            DoMarkDeadByBaseName(steamId64, displacedBase, newestJson);
        } else {
            LOG_BASIC("[DinoFolders] Displaced active dino %ls for %ls (growth=%.3f < %.2f) — deleted, not counted as dying.",
                displacedBase.c_str(), steamId64.c_str(), growth, ETUM::companion::g_companionCfg.dinoStoredLoadGrowthThreshold);
            if (useMysql()) {
                dbDeleteLife(steamId64, displacedBase); // snapshots cascade, see schema.sql FK
            } else {
                std::error_code rmec;
                fs::remove_all(FolderPath(steamId64, displacedBase, L"active"), rmec);
            }
        }
    }

    // ── Reactivate the dead dino ─────────────────────────────────────────
    if (useMysql()) {
        dbUpdateLifeState(steamId64, deadBaseName, "dead", "active");
    } else {
        RenameInPlace(FolderPath(steamId64, deadBaseName, L"dead"), FolderPath(steamId64, deadBaseName, L"active"));
        std::error_code lookupEc;
        fs::remove(fs::path(DeadLookupRoot(steamId64)) / (deadBaseName + L".json"), lookupEc);
    }

    MarkPendingRestore(steamId64, deadBaseName);
    return true;
}

std::vector<DinoFolderSummary> ListDeadDinos(const std::wstring& steamId64)
{
    if (useMysql()) return dbListLifeSummaries(steamId64, "dead");
    return ListSuffixedFolders(steamId64, L"dead");
}

std::vector<DinoFolderSummary> ListStoredDinos(const std::wstring& steamId64)
{
    if (useMysql()) return dbListLifeSummaries(steamId64, "stored");
    return ListSuffixedFolders(steamId64, L"stored");
}

std::optional<DinoFolderSummary> GetActiveDino(const std::wstring& steamId64)
{
    std::wstring baseName;
    {
        std::lock_guard<std::mutex> lk(s_activeMtx);
        auto it = s_active.find(steamId64);
        if (it == s_active.end()) return std::nullopt;
        baseName = it->second.baseName;
    }

    if (useMysql()) return dbSnapshotCountAndNewest(steamId64, baseName);

    fs::path dir = FolderPath(steamId64, baseName, L"active");
    auto timestamps = ListTimestampsIn(dir);
    DinoFolderSummary s;
    s.baseName = baseName;
    s.snapshotCount = timestamps.size();
    s.newestSnapshotEpochMs = timestamps.empty() ? 0 : timestamps.back();
    return s;
}

std::vector<uint64_t> ListSnapshotTimestamps(const std::wstring& steamId64,
    const std::wstring& category, const std::wstring& baseName)
{
    const wchar_t* suffix = nullptr;
    if (!ResolveCategorySuffix(category, suffix)) return {};
    // category isn't needed for the DB query itself — snapshots aren't
    // scoped by state (see player_dino_snapshots' own schema comment) —
    // but ResolveCategorySuffix above still validates it's a real category
    // rather than silently accepting garbage input.
    if (useMysql()) return dbListSnapshotTimestamps(steamId64, baseName);
    return ListTimestampsIn(FolderPath(steamId64, baseName, suffix));
}

std::string ReadSnapshotJson(const std::wstring& steamId64, const std::wstring& category,
    const std::wstring& baseName, uint64_t epochMs)
{
    const wchar_t* suffix = nullptr;
    if (!ResolveCategorySuffix(category, suffix)) return {};
    if (useMysql()) return dbReadSnapshotJsonByEpoch(steamId64, baseName, epochMs);
    return ReadFileRaw(FolderPath(steamId64, baseName, suffix) / (std::to_wstring(epochMs) + L".json"));
}

std::string ReadDeadDinoSummaryJson(const std::wstring& steamId64, const std::wstring& baseName)
{
    // The life's current state doesn't
    // matter for this read — the newest capture for this base_name is the
    // newest capture regardless — see dbNewestSnapshotJson's own comment.
    if (useMysql()) return dbNewestSnapshotJson(steamId64, baseName);
    return ReadFileRaw(fs::path(DeadLookupRoot(steamId64)) / (baseName + L".json"));
}

std::string ReadStoredDinoSummaryJson(const std::wstring& steamId64, const std::wstring& baseName)
{
    if (useMysql()) return dbNewestSnapshotJson(steamId64, baseName);
    return ReadFileRaw(fs::path(StoredLookupRoot(steamId64)) / (baseName + L".json"));
}

void WriteLiveDinoFile(const std::wstring& steamId64, const std::string& jsonText)
{
    // Added after the first two stages —
    // see schema.sql's player_live_dino comment for why this was initially
    // scoped out and then brought back in. Health-reaches-0-in-this-data is
    // the authoritative death signal for the snapshot system (see this
    // function's own header comment) — that logic lives in the caller,
    // unaffected by which backend this write lands in.
    if (useMysql()) { dbUpsertLiveDino(steamId64, jsonText); return; }
    WriteFileRaw(fs::path(PlayerRoot(steamId64)) / L"live_dino.json", jsonText);
}

std::string ReadLiveDinoJson(const std::wstring& steamId64)
{
    if (useMysql()) return dbPeekLiveDino(steamId64);
    return ReadFileRaw(fs::path(PlayerRoot(steamId64)) / L"live_dino.json");
}

// ── Dead-dino player metadata (custom names + favorites) ────────────────

DinoMetaResult SetDeadDinoCustomName(const std::wstring& steamId64, const std::wstring& baseName,
    const std::wstring& customName)
{
    // ReadDeadDinoSummaryJson already routes to dbNewestSnapshotJson under
    // useMysql() (see its own branch, stage 2) — this existence check is
    // backend-agnostic as written, no change needed here.
    if (ReadDeadDinoSummaryJson(steamId64, baseName).empty()) return DinoMetaResult::NotFound;

    if (useMysql()) {
        dbUpsertMetaCustomName(steamId64, baseName, customName);
        return DinoMetaResult::Ok;
    }
    auto meta = LoadDeadDinoMetaMap(steamId64);
    meta[baseName].customName = customName; // favorited defaults false if this is a new entry
    SaveDeadDinoMetaMap(steamId64, meta);
    return DinoMetaResult::Ok;
}

DinoMetaResult SetStoredDinoCustomName(const std::wstring& steamId64, const std::wstring& baseName,
    const std::wstring& customName)
{
    if (ReadStoredDinoSummaryJson(steamId64, baseName).empty()) return DinoMetaResult::NotFound;

    if (useMysql()) {
        dbUpsertMetaCustomName(steamId64, baseName, customName);
        return DinoMetaResult::Ok;
    }
    auto meta = LoadStoredDinoMetaMap(steamId64);
    meta[baseName].customName = customName;
    SaveStoredDinoMetaMap(steamId64, meta);
    return DinoMetaResult::Ok;
}

DinoMetaResult SetDeadDinoFavorite(const std::wstring& steamId64, const std::wstring& baseName,
    bool favorited)
{
    if (ReadDeadDinoSummaryJson(steamId64, baseName).empty()) return DinoMetaResult::NotFound;

    if (useMysql()) {
        // Same policy as the file path below: the cap only applies when
        // actually ADDING a new favorite.
        if (favorited) {
            MetaRow row = dbGetMetaRow(steamId64, baseName);
            bool alreadyFavorited = row.found && row.favorited;
            if (!alreadyFavorited) {
                size_t currentFavorites = dbCountFavoritedDead(steamId64);
                if (currentFavorites >= (size_t)ETUM::companion::g_companionCfg.maxFavoriteDeadDinos)
                    return DinoMetaResult::FavoriteCapReached;
            }
        }
        dbUpsertMetaFavorite(steamId64, baseName, favorited);
        return DinoMetaResult::Ok;
    }

    auto meta = LoadDeadDinoMetaMap(steamId64);
    if (favorited) {
        // Cap only applies when actually ADDING a new favorite — toggling
        // an already-favorited one, or unfavoriting, never blocked by it.
        bool alreadyFavorited = meta.count(baseName) && meta[baseName].favorited;
        if (!alreadyFavorited) {
            size_t currentFavorites = 0;
            for (const auto& [b, m] : meta) if (m.favorited) ++currentFavorites;
            if (currentFavorites >= (size_t)ETUM::companion::g_companionCfg.maxFavoriteDeadDinos) return DinoMetaResult::FavoriteCapReached;
        }
    }
    meta[baseName].favorited = favorited;
    SaveDeadDinoMetaMap(steamId64, meta);
    return DinoMetaResult::Ok;
}

std::vector<DeadDinoInfo> ListMyDeadDinos(const std::wstring& steamId64)
{
    std::vector<DeadDinoInfo> out;

    if (useMysql()) {
        for (const auto& baseName : dbListLifeBaseNames(steamId64, "dead")) {
            std::string text = dbNewestSnapshotJson(steamId64, baseName);
            if (text.empty()) continue;

            ETUM::dino_restore::DinoFullSnapshot snap;
            if (!ETUM::dino_restore::ParseJsonToSnapshot(text, snap)) {
                LOG_WARN("[DinoFolders] ListMyDeadDinos: %ls failed to parse — skipping this one entry, "
                    "not the whole list", baseName.c_str());
                continue;
            }

            DeadDinoInfo info;
            info.baseName = baseName;
            info.species = ExtractSpeciesName(snap.classPath);
            info.diedAtEpochMs = snap.capturedAtMs;
            info.howDied = snap.howDied;
            MetaRow meta = dbGetMetaRow(steamId64, baseName);
            if (meta.found) { info.customName = meta.customName; info.favorited = meta.favorited; }
            out.push_back(std::move(info));
        }
        std::sort(out.begin(), out.end(), [](const DeadDinoInfo& a, const DeadDinoInfo& b) {
            if (a.species != b.species) return a.species < b.species;
            return a.diedAtEpochMs > b.diedAtEpochMs;
        });
        return out;
    }

    fs::path root = fs::path(DeadLookupRoot(steamId64));
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;

    auto meta = LoadDeadDinoMetaMap(steamId64);

    for (auto& entry : fs::directory_iterator(root, ec)) {
        std::error_code dec;
        if (!entry.is_regular_file(dec)) continue;
        if (entry.path().extension() != L".json") continue;

        std::string text = ReadFileRaw(entry.path());
        if (text.empty()) continue;

        ETUM::dino_restore::DinoFullSnapshot snap;
        if (!ETUM::dino_restore::ParseJsonToSnapshot(text, snap)) {
            LOG_WARN("[DinoFolders] ListMyDeadDinos: %ls failed to parse — skipping this one entry, "
                "not the whole list", entry.path().filename().wstring().c_str());
            continue;
        }

        DeadDinoInfo info;
        info.baseName = entry.path().stem().wstring(); // filename without ".json"
        info.species = ExtractSpeciesName(snap.classPath);
        info.diedAtEpochMs = snap.capturedAtMs;
        info.howDied = snap.howDied;   // see DeadDinoInfo::howDied
        auto metaIt = meta.find(info.baseName);
        if (metaIt != meta.end()) {
            info.customName = metaIt->second.customName;
            info.favorited = metaIt->second.favorited;
        }
        out.push_back(std::move(info));
    }

    std::sort(out.begin(), out.end(), [](const DeadDinoInfo& a, const DeadDinoInfo& b) {
        if (a.species != b.species) return a.species < b.species;   // species ascending
        return a.diedAtEpochMs > b.diedAtEpochMs;                    // newest death first within species
    });
    return out;
}

std::wstring CreateStoredDinoFromSnapshot(const std::wstring& steamId64,
    const std::string& snapshotJson, const std::string& classPathA, uint64_t nowWallClockMs)
{
    // A stored dino is a folder plus a lookup JSON. Everything else in this
    // file gets there by moving an ACTIVE folder across; this is the only
    // path that makes one from nothing, because an admin-authored dino was
    // never alive to have a folder.
    const std::wstring baseName = MakeDinoBaseName(classPathA, nowWallClockMs);
    const std::wstring key = MakeSnapshotKey(steamId64, classPathA, nowWallClockMs);

    if (useMysql()) {
        // Mints the life directly into 'stored' (dbInsertLife's state
        // param — see its own updated comment) rather than active->stored
        // like every other path into this table, for the same "never
        // alive" reason the file path's own comment gives.
        if (!dbInsertLife(steamId64, baseName, key, "stored")) {
            LOG_WARN("[DinoFolders] CreateStoredDinoFromSnapshot: dbInsertLife failed for %ls",
                steamId64.c_str());
            return std::wstring();
        }
        dbInsertSnapshot(steamId64, baseName, nowWallClockMs, snapshotJson);
        return baseName;
    }

    std::error_code ec;
    fs::create_directories(FolderPath(steamId64, baseName, L"stored"), ec);
    if (ec) {
        LOG_WARN("[DinoFolders] CreateStoredDinoFromSnapshot: couldn't create folder for %ls: %hs",
            steamId64.c_str(), ec.message().c_str());
        return std::wstring();
    }

    // Same key every other dino gets, for the same reason — see
    // MakeSnapshotKey. An admin-created dino is a real dino from here on.
    // (Reuses the `key` computed above rather than calling MakeSnapshotKey
    // a second time — it mixes in a random nonce, so a second call would
    // silently mint a DIFFERENT key than the one the DB branch above used.)
    WriteSnapshotKey(steamId64, baseName, L"stored", key);

    fs::create_directories(fs::path(StoredLookupRoot(steamId64)), ec);
    WriteFileRaw(fs::path(StoredLookupRoot(steamId64)) / (baseName + L".json"), snapshotJson);

    return baseName;
}

int CountStoredAgainstCap(const std::wstring& steamId64)
{
    int n = 0;
    for (const auto& d : ListMyStoredDinos(steamId64))
        if (!d.isAdminGift) ++n;
    return n;
}

bool MarkStoredDinoAsAdminGift(const std::wstring& steamId64, const std::wstring& baseName)
{
    // Must already be stored — this tags an entry, it does not create one.
    if (ReadStoredDinoSummaryJson(steamId64, baseName).empty()) return false;

    if (useMysql()) {
        dbUpsertMetaAdminGift(steamId64, baseName);
        LOG_BASIC("[DinoFolders] Marked %ls as an admin gift for %ls — it will not count against their "
            "storage cap.", baseName.c_str(), steamId64.c_str());
        return true;
    }

    auto meta = LoadStoredDinoMetaMap(steamId64);
    meta[baseName].isAdminGift = true;
    SaveStoredDinoMetaMap(steamId64, meta);

    LOG_BASIC("[DinoFolders] Marked %ls as an admin gift for %ls — it will not count against their "
        "storage cap.", baseName.c_str(), steamId64.c_str());
    return true;
}

std::vector<StoredDinoInfo> ListMyStoredDinos(const std::wstring& steamId64)
{
    std::vector<StoredDinoInfo> out;

    if (useMysql()) {
        for (const auto& baseName : dbListLifeBaseNames(steamId64, "stored")) {
            std::string text = dbNewestSnapshotJson(steamId64, baseName);
            if (text.empty()) continue;

            ETUM::dino_restore::DinoFullSnapshot snap;
            if (!ETUM::dino_restore::ParseJsonToSnapshot(text, snap)) {
                LOG_WARN("[DinoFolders] ListMyStoredDinos: %ls failed to parse — skipping this one entry, "
                    "not the whole list", baseName.c_str());
                continue;
            }

            StoredDinoInfo info;
            info.baseName = baseName;
            info.species = ExtractSpeciesName(snap.classPath);
            info.storedAtEpochMs = snap.capturedAtMs;
            MetaRow meta = dbGetMetaRow(steamId64, baseName);
            if (meta.found) { info.customName = meta.customName; info.isAdminGift = meta.isAdminGift; }
            out.push_back(std::move(info));
        }
        std::sort(out.begin(), out.end(), [](const StoredDinoInfo& a, const StoredDinoInfo& b) {
            return a.storedAtEpochMs > b.storedAtEpochMs;
        });
        return out;
    }

    fs::path root = fs::path(StoredLookupRoot(steamId64));
    std::error_code ec;
    if (!fs::exists(root, ec)) return out;

    auto meta = LoadStoredDinoMetaMap(steamId64);

    for (auto& entry : fs::directory_iterator(root, ec)) {
        std::error_code dec;
        if (!entry.is_regular_file(dec)) continue;
        if (entry.path().extension() != L".json") continue;

        std::string text = ReadFileRaw(entry.path());
        if (text.empty()) continue;

        ETUM::dino_restore::DinoFullSnapshot snap;
        if (!ETUM::dino_restore::ParseJsonToSnapshot(text, snap)) {
            LOG_WARN("[DinoFolders] ListMyStoredDinos: %ls failed to parse — skipping this one entry, "
                "not the whole list", entry.path().filename().wstring().c_str());
            continue;
        }

        StoredDinoInfo info;
        info.baseName = entry.path().stem().wstring(); // filename without ".json"
        info.species = ExtractSpeciesName(snap.classPath);
        info.storedAtEpochMs = snap.capturedAtMs;
        auto metaIt = meta.find(info.baseName);
        if (metaIt != meta.end()) {
            info.customName  = metaIt->second.customName;
            info.isAdminGift = metaIt->second.isAdminGift;
        }
        out.push_back(std::move(info));
    }

    std::sort(out.begin(), out.end(), [](const StoredDinoInfo& a, const StoredDinoInfo& b) {
        return a.storedAtEpochMs > b.storedAtEpochMs; // newest stored first
    });
    return out;
}

// ── Dino Storage ──────────────────────────────────────────────────────────

DinoStorageSlotsCache g_dinoStorageSlots;

int DinoStorageSlotsCache::GetOrLoad(const std::wstring& steamId64)
{
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        auto it = m_purchased.find(steamId64);
        if (it != m_purchased.end()) return it->second;
    }
    // Warm-start read happens OUTSIDE the lock, same reasoning as
    // PointsCache::GetOrLoad — PeekPurchasedStorageSlots does its own
    // synchronous file I/O, no need to hold this cache's lock for that.
    int loaded = static_cast<int>(ETUM::g_playerStore.PeekPurchasedStorageSlots(steamId64));

    std::lock_guard<std::mutex> lk(m_mtx);
    auto it = m_purchased.find(steamId64);
    if (it != m_purchased.end()) return it->second; // another thread won the race
    m_purchased[steamId64] = loaded;
    return loaded;
}

int DinoStorageSlotsCache::ApplyDelta(const std::wstring& steamId64, int delta)
{
    GetOrLoad(steamId64); // ensures a cache entry exists before the write lock below

    std::lock_guard<std::mutex> lk(m_mtx);
    int newCount = m_purchased[steamId64] + delta;
    m_purchased[steamId64] = newCount;
    return newCount;
}

int GetTotalStorageSlots(const std::wstring& steamId64)
{
    const auto& cfg = ETUM::companion::g_companionCfg;
    int total = static_cast<int>(cfg.dinoStorageDefaultSlots) + g_dinoStorageSlots.GetOrLoad(steamId64);
    int maxSlots = static_cast<int>(cfg.dinoStorageMaxSlots);
    return total > maxSlots ? maxSlots : total;
}

// ── MySQL Transfer — live dino group ──────────

namespace {

// Structural JSON equality (object key order / whitespace / number formatting don't matter).
bool JsonSame(const ETUM::json::JsonValue& a, const ETUM::json::JsonValue& b)
{
    using T = ETUM::json::JsonValue::Type;
    if (a.type != b.type) return false;
    switch (a.type) {
    case T::Null:   return true;
    case T::Bool:   return a.boolVal == b.boolVal;
    case T::Number: return a.numVal == b.numVal;
    case T::String: return a.strVal == b.strVal;
    case T::Array:
        if (a.arrVal.size() != b.arrVal.size()) return false;
        for (size_t i = 0; i < a.arrVal.size(); ++i) if (!JsonSame(a.arrVal[i], b.arrVal[i])) return false;
        return true;
    case T::Object:
        if (a.objVal.size() != b.objVal.size()) return false;
        for (const auto& [k, v] : a.objVal) {
            auto it = b.objVal.find(k);
            if (it == b.objVal.end() || !JsonSame(v, it->second)) return false;
        }
        return true;
    }
    return false;
}

bool LiveJsonSame(const std::string& x, const std::string& y)
{
    ETUM::json::JsonValue a, b;
    if (!ETUM::json::Parse(x, a) || !ETUM::json::Parse(y, b)) return false;
    return JsonSame(a, b);
}

// steamId64 -> raw live_dino.json text, for every player folder that has one.
std::unordered_map<std::string, std::string> ReadAllLiveFiles()
{
    std::unordered_map<std::string, std::string> out;
    std::error_code ec;
    fs::path root(ETUM::companion::g_companionCfg.playersDir);
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        fs::path f = it->path() / L"live_dino.json";
        if (!fs::exists(f, ec)) continue;
        out[ToNarrow(it->path().filename().wstring())] = ReadFileRaw(f);
    }
    return out;
}

// player_live_dino no longer has a
// payload_json column to read directly — each row's JSON text is
// rebuilt from its 173 field columns via RebuildSnapshotJsonFromColumns
// (the same core RebuildSnapshotJsonFromWideRow uses), once per row here
// since this needs every row, not just one.
bool ReadAllLiveRows(std::unordered_map<std::string, std::string>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query("SELECT * FROM player_live_dino", &rs)) return false;
    size_t cS = ColumnIndex(rs, "steam_id64");
    if (cS == SIZE_MAX) return false;
    const auto& cols = rs.columnNames();
    for (const auto& row : rs.rows()) {
        if (cS >= row.size() || !row[cS].has_value()) continue;
        out[*row[cS]] = RebuildSnapshotJsonFromColumns(cols, row);
    }
    return true;
}

} // anonymous namespace

void LiveDinoTransferCount(ETUM::transfer::Counts& out)
{
    if (!ETUM::companion::g_companionCfg.playersDir.empty())
        out.file = (int64_t)ReadAllLiveFiles().size();
    if (useMysql()) {
        std::unordered_map<std::string, std::string> d;
        if (ReadAllLiveRows(d)) out.mysql = (int64_t)d.size();
    }
}

void LiveDinoTransfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    if (!useMysql()) { o.Fatal("MySQL mirroring is off or the MySQL server could not be reached."); return; }
    if (ETUM::companion::g_companionCfg.playersDir.empty()) { o.Fatal("The players folder path isn't initialised yet."); return; }

    auto fileRecs = ReadAllLiveFiles();
    std::unordered_map<std::string, std::string> dbRecs;
    // A failed read must be fatal, not "empty": the upserts below would overwrite rows we failed to see.
    if (!ReadAllLiveRows(dbRecs)) { o.Fatal("Could not read the live dino table."); return; }

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        for (const auto& [steam, text] : fileRecs) {
            auto it = dbRecs.find(steam);
            if (it != dbRecs.end()) {
                if (LiveJsonSame(text, it->second)) o.Identical(steam);
                else o.Skip("player " + steam + ": live dino differs between files and MySQL — MySQL copy kept");
                continue;
            }
            ETUM::json::JsonValue probe;
            if (text.empty() || !ETUM::json::Parse(text, probe)) {
                o.Fail("player " + steam + ": live_dino.json is empty or not valid JSON");
                continue;
            }
            if (dbUpsertLiveDino(ToWide(steam), text)) o.Moved(steam);
            else o.Fail("player " + steam + ": the database write failed");
        }
        return;
    }

    // MysqlToFile
    for (const auto& [steam, text] : dbRecs) {
        auto it = fileRecs.find(steam);
        if (it != fileRecs.end()) {
            if (LiveJsonSame(text, it->second)) o.Identical(steam);
            else o.Skip("player " + steam + ": live dino differs between MySQL and files — file copy kept");
            continue;
        }
        fs::path f = fs::path(PlayerRoot(ToWide(steam))) / L"live_dino.json";
        std::error_code ec;
        fs::create_directories(f.parent_path(), ec);
        bool ok = false;
        {
            std::ofstream out(f, std::ios::binary | std::ios::trunc);
            if (out.is_open()) { out << text; ok = out.good(); }
        }
        if (ok) o.Moved(steam);
        else o.Fail("player " + steam + ": the file write failed");
    }
}

size_t LiveDinoTransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    size_t removed = 0;
    if (dir == ETUM::transfer::Direction::FileToMysql) {
        // Only live_dino.json — the player's folder holds everything else (snapshots, meta) and stays.
        for (const auto& k : keys) {
            std::error_code ec;
            if (fs::remove(fs::path(PlayerRoot(ToWide(k))) / L"live_dino.json", ec)) ++removed;
        }
        return removed;
    }
    if (!useMysql()) return 0;
    for (const auto& k : keys) {
        ETUM::mysql::PreparedStatement st(s_mysql);
        if (!st.Prepare("DELETE FROM player_live_dino WHERE steam_id64 = ?")) continue;
        st.BindString(k);
        if (st.Execute() && st.AffectedRows() > 0) ++removed;
    }
    return removed;
}

// ── MySQL Transfer — dino lives group ───────

namespace {

const wchar_t* const kLifeStates[] = { L"active", L"dead", L"stored", L"tempstore" };

struct XLife {
    std::wstring steam;
    std::wstring base;
    std::wstring state;      // "active" | "dead" | "stored" | "tempstore"
    std::wstring snapKey;
    std::vector<uint64_t> epochs; // ascending
};
struct XMeta { std::wstring customName; bool favorited = false; bool isAdminGift = false; };

std::string XKey(const std::wstring& steam, const std::wstring& base) { return ToNarrow(steam) + "|" + ToNarrow(base); }
bool XSplitKey(const std::string& key, std::wstring& steam, std::wstring& base)
{
    size_t bar = key.find('|');
    if (bar == std::string::npos || bar == 0 || bar + 1 >= key.size()) return false;
    steam = ToWide(key.substr(0, bar));
    base = ToWide(key.substr(bar + 1));
    return true;
}

std::vector<std::wstring> XListPlayerIds()
{
    std::vector<std::wstring> out;
    std::error_code ec;
    fs::path root(ETUM::companion::g_companionCfg.playersDir);
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (it->is_directory(dec)) out.push_back(it->path().filename().wstring());
    }
    return out;
}

// Every life folder for one player, from disk.
void XScanPlayerLives(const std::wstring& steam, std::vector<XLife>& out)
{
    for (const wchar_t* st : kLifeStates) {
        std::wstring suffixStr = std::wstring(L"_") + st;
        std::error_code ec;
        fs::path root(SnapshotsRoot(steam));
        if (!fs::exists(root, ec)) return;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code dec;
            if (!it->is_directory(dec)) continue;
            std::wstring name = it->path().filename().wstring();
            if (name.size() <= suffixStr.size() || name.compare(name.size() - suffixStr.size(), suffixStr.size(), suffixStr) != 0) continue;
            XLife l;
            l.steam = steam;
            l.base = name.substr(0, name.size() - suffixStr.size());
            l.state = st;
            // snapKey is filled in by XScanAllFileLives via XReadKeyFromFile — ReadSnapshotKey() would hit MySQL here.
            l.epochs = ListTimestampsIn(it->path());
            out.push_back(std::move(l));
        }
    }
}

// ReadSnapshotKey() routes to MySQL whenever mirroring is on, which is always the case during a
// transfer — so the file side's key is read straight from the folder here.
std::wstring XReadKeyFromFile(const std::wstring& steam, const std::wstring& base, const std::wstring& state)
{
    const std::string raw = ReadFileRaw(fs::path(FolderPath(steam, base, state.c_str())) / kSnapshotKeyFile);
    size_t end = raw.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) return {};
    return ToWide(raw.substr(0, end + 1));
}

void XScanAllFileLives(std::unordered_map<std::string, XLife>& out)
{
    for (const auto& steam : XListPlayerIds()) {
        std::vector<XLife> v;
        XScanPlayerLives(steam, v);
        for (auto& l : v) {
            l.snapKey = XReadKeyFromFile(l.steam, l.base, l.state);
            out[XKey(l.steam, l.base)] = std::move(l);
        }
    }
}

bool XLoadDbLives(std::unordered_map<std::string, XLife>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!s_mysql.Query("SELECT steam_id64, base_name, state, snapshot_key FROM player_dino_lives", &rs)) return false;
    size_t cS = ColumnIndex(rs, "steam_id64"), cB = ColumnIndex(rs, "base_name"),
           cSt = ColumnIndex(rs, "state"), cK = ColumnIndex(rs, "snapshot_key");
    if (cS == SIZE_MAX || cB == SIZE_MAX || cSt == SIZE_MAX) return false;
    for (const auto& row : rs.rows()) {
        if (cS >= row.size() || cB >= row.size() || cSt >= row.size() ||
            !row[cS].has_value() || !row[cB].has_value() || !row[cSt].has_value()) continue;
        XLife l;
        l.steam = ToWide(*row[cS]);
        l.base = ToWide(*row[cB]);
        l.state = ToWide(*row[cSt]);
        if (cK != SIZE_MAX && cK < row.size() && row[cK].has_value()) l.snapKey = ToWide(*row[cK]);
        out[XKey(l.steam, l.base)] = std::move(l);
    }
    for (auto& [key, l] : out) l.epochs = dbListSnapshotTimestamps(l.steam, l.base); // mode-aware (blob or wide)
    return true;
}

// File-side meta for one player, merged into one per-base view (dead file: favorited; stored file: admin gift).
std::unordered_map<std::wstring, XMeta> XFileMeta(const std::wstring& steam)
{
    std::unordered_map<std::wstring, XMeta> out;
    for (const auto& [base, m] : LoadDeadDinoMetaMap(steam)) { XMeta& x = out[base]; x.customName = m.customName; x.favorited = m.favorited; }
    for (const auto& [base, m] : LoadStoredDinoMetaMap(steam)) {
        XMeta& x = out[base];
        if (x.customName.empty()) x.customName = m.customName;
        x.isAdminGift = m.isAdminGift;
    }
    return out;
}

bool XMetaEmpty(const XMeta& m) { return m.customName.empty() && !m.favorited && !m.isAdminGift; }
bool XMetaSame(const XMeta& a, const XMeta& b) { return a.customName == b.customName && a.favorited == b.favorited && a.isAdminGift == b.isAdminGift; }

XMeta XDbMeta(const std::wstring& steam, const std::wstring& base, bool& found)
{
    MetaRow r = dbGetMetaRow(steam, base);
    found = r.found;
    XMeta m; m.customName = r.customName; m.favorited = r.favorited; m.isAdminGift = r.isAdminGift;
    return m;
}

bool XWriteDbMeta(const std::wstring& steam, const std::wstring& base, const XMeta& m)
{
    bool ok = true;
    if (!m.customName.empty()) ok = dbUpsertMetaCustomName(steam, base, m.customName) && ok;
    if (m.favorited)           ok = dbUpsertMetaFavorite(steam, base, true) && ok;
    if (m.isAdminGift)         ok = dbUpsertMetaAdminGift(steam, base) && ok;
    return ok;
}

// Rewrites this player's two meta files to include `base`'s meta. Only the part each file can hold is written.
bool XWriteFileMeta(const std::wstring& steam, const std::wstring& base, const std::wstring& state, const XMeta& m)
{
    if (state == L"dead") {
        auto map = LoadDeadDinoMetaMap(steam);
        DeadDinoMeta d; d.customName = m.customName; d.favorited = m.favorited;
        map[base] = d;
        SaveDeadDinoMetaMap(steam, map);
    } else if (state == L"stored") {
        auto map = LoadStoredDinoMetaMap(steam);
        StoredDinoMeta d; d.customName = m.customName; d.isAdminGift = m.isAdminGift;
        map[base] = d;
        SaveStoredDinoMetaMap(steam, map);
    } else {
        return false; // active/tempstore: no file representation
    }
    return true;
}

} // anonymous namespace

void DinoLivesTransferCount(ETUM::transfer::Counts& out)
{
    if (!ETUM::companion::g_companionCfg.playersDir.empty()) {
        std::unordered_map<std::string, XLife> f;
        XScanAllFileLives(f);
        out.file = (int64_t)f.size();
    }
    if (useMysql()) {
        ETUM::mysql::ResultSet rs;
        if (s_mysql.Query("SELECT COUNT(*) AS c FROM player_dino_lives", &rs)) {
            auto c = rs.firstRow("c");
            out.mysql = c ? (int64_t)std::strtoll(c->c_str(), nullptr, 10) : 0;
        }
    }
}

void DinoLivesTransfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    if (!useMysql()) { o.Fatal("MySQL mirroring is off or the MySQL server could not be reached."); return; }
    if (ETUM::companion::g_companionCfg.playersDir.empty()) { o.Fatal("The players folder path isn't initialised yet."); return; }

    std::unordered_map<std::string, XLife> fileLives, dbLives;
    XScanAllFileLives(fileLives);
    // A failed read must be fatal, not "empty" — otherwise everything would look new and be re-inserted.
    if (!XLoadDbLives(dbLives)) { o.Fatal("Could not read the dino lives table."); return; }

    const bool toDb = (dir == ETUM::transfer::Direction::FileToMysql);
    const auto& src = toDb ? fileLives : dbLives;
    const auto& dst = toDb ? dbLives : fileLives;
    const char* dstName = toDb ? "MySQL" : "the files";

    std::unordered_map<std::wstring, std::unordered_map<std::wstring, XMeta>> fileMetaCache; // steam -> (base -> meta)
    auto fileMetaFor = [&](const std::wstring& steam) -> std::unordered_map<std::wstring, XMeta>& {
        auto it = fileMetaCache.find(steam);
        if (it == fileMetaCache.end()) it = fileMetaCache.emplace(steam, XFileMeta(steam)).first;
        return it->second;
    };

    for (const auto& [key, life] : src) {
        // Existing on the destination: identical, or skip. Never overwrite.
        auto dit = dst.find(key);
        if (dit != dst.end()) {
            const XLife& d = dit->second;
            if (d.state == life.state && d.epochs == life.epochs) o.Identical(key);
            else o.Skip("dino " + key + ": exists in both with a different state or different captures ("
                        + ToNarrow(life.state) + "/" + std::to_string(life.epochs.size()) + " vs "
                        + ToNarrow(d.state) + "/" + std::to_string(d.epochs.size()) + ") — " + dstName + " copy kept");
            continue;
        }

        // Meta that travels with this life (if any).
        XMeta meta; bool haveMeta = false;
        if (toDb) { auto& mm = fileMetaFor(life.steam); auto mit = mm.find(life.base); if (mit != mm.end() && !XMetaEmpty(mit->second)) { meta = mit->second; haveMeta = true; } }
        else { bool f = false; meta = XDbMeta(life.steam, life.base, f); haveMeta = f && !XMetaEmpty(meta); }

        if (toDb) {
            if (!dbInsertLife(life.steam, life.base, life.snapKey, ToNarrow(life.state).c_str())) {
                o.Fail("dino " + key + ": could not create the life row"); continue;
            }
            bool allOk = true;
            for (uint64_t ep : life.epochs) {
                std::string text = ReadFileRaw(fs::path(FolderPath(life.steam, life.base, life.state.c_str())) / (std::to_wstring(ep) + L".json"));
                if (text.empty() || !dbInsertSnapshot(life.steam, life.base, ep, text)) { allOk = false; break; }
            }
            if (!allOk) {
                dbDeleteLife(life.steam, life.base); // FK cascade clears any captures already inserted
                o.Fail("dino " + key + ": a capture could not be read or written — nothing was kept for this dino");
                continue;
            }
            if (haveMeta && !XWriteDbMeta(life.steam, life.base, meta))
                LOG_WARN("[Transfer] dino %s: life moved but its custom name/favorite could not be fully written", key.c_str());
            o.Moved(key);
        } else {
            fs::path dir_ = FolderPath(life.steam, life.base, life.state.c_str());
            std::error_code ec;
            fs::create_directories(dir_, ec);
            bool allOk = !ec;
            if (allOk && !life.snapKey.empty()) {
                WriteFileRaw(dir_ / kSnapshotKeyFile, ToNarrow(life.snapKey));
            }
            std::string newestText; uint64_t newestEp = 0;
            for (uint64_t ep : life.epochs) {
                if (!allOk) break;
                std::string text = dbReadSnapshotJsonByEpoch(life.steam, life.base, ep);
                if (text.empty()) { allOk = false; break; }
                std::ofstream f(dir_ / (std::to_wstring(ep) + L".json"), std::ios::binary | std::ios::trunc);
                if (!f.is_open()) { allOk = false; break; }
                f << text;
                if (!f.good()) { allOk = false; break; }
                if (ep >= newestEp) { newestEp = ep; newestText = std::move(text); }
            }
            if (!allOk) {
                fs::remove_all(dir_, ec); // don't leave a half-written folder that file mode would mistake for a real life
                o.Fail("dino " + key + ": a capture could not be read or written — nothing was kept for this dino");
                continue;
            }
            // The flat "newest snapshot" lookup file file-mode keeps for dead and stored dinos.
            if (!newestText.empty() && (life.state == L"dead" || life.state == L"stored")) {
                const std::wstring root = (life.state == L"dead") ? DeadLookupRoot(life.steam) : StoredLookupRoot(life.steam);
                WriteFileRaw(fs::path(root) / (life.base + L".json"), newestText);
            }
            if (haveMeta && !XWriteFileMeta(life.steam, life.base, life.state, meta)) {
                LOG_DIAG("[Transfer] dino %s is %ls — its custom name/favorite has no file representation, not written",
                    key.c_str(), life.state.c_str());
            }
            o.Moved(key);
        }
    }
}

size_t DinoLivesTransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    size_t removed = 0;
    if (!useMysql()) return 0;

    for (const auto& key : keys) {
        std::wstring steam, base;
        if (!XSplitKey(key, steam, base)) continue;

        if (dir == ETUM::transfer::Direction::FileToMysql) {
            // Source = files. Remove the life's folder + lookup file; remove its meta entry only
            // if MySQL now holds identical meta (never discard meta the destination doesn't have).
            std::wstring state;
            for (const wchar_t* st : kLifeStates) {
                std::error_code ec;
                if (fs::exists(FolderPath(steam, base, st), ec)) { state = st; break; }
            }
            if (state.empty()) continue;
            std::error_code ec;
            fs::remove_all(FolderPath(steam, base, state.c_str()), ec);
            fs::remove(fs::path(DeadLookupRoot(steam)) / (base + L".json"), ec);
            fs::remove(fs::path(StoredLookupRoot(steam)) / (base + L".json"), ec);

            auto fileMeta = XFileMeta(steam);
            auto mit = fileMeta.find(base);
            if (mit != fileMeta.end() && !XMetaEmpty(mit->second)) {
                bool found = false;
                XMeta dbm = XDbMeta(steam, base, found);
                if (found && XMetaSame(dbm, mit->second)) {
                    auto dead = LoadDeadDinoMetaMap(steam);   if (dead.erase(base))   SaveDeadDinoMetaMap(steam, dead);
                    auto stored = LoadStoredDinoMetaMap(steam); if (stored.erase(base)) SaveStoredDinoMetaMap(steam, stored);
                }
            }
            ++removed;
        } else {
            // Source = MySQL. Capture the DB meta first, drop the life (captures cascade), then drop the
            // meta row only if the files hold identical meta.
            bool found = false;
            XMeta dbm = XDbMeta(steam, base, found);
            if (!dbDeleteLife(steam, base)) continue;
            if (found) {
                auto fileMeta = XFileMeta(steam);
                auto mit = fileMeta.find(base);
                if (mit != fileMeta.end() && XMetaSame(mit->second, dbm)) dbDeleteMetaRow(steam, base);
            }
            ++removed;
        }
    }
    return removed;
}

} // namespace ETUM::dino_folders
