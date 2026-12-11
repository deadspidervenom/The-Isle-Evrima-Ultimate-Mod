// ============================================================
// PURPOSE: mod_companion_bans.h implementation.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fstream>
#include <sstream>
#include <thread>
#include <cstdlib> // strtoull — Load's MySQL branch parsing ticks columns back out
#include <unordered_set>

#include "mod_companion_bans.h"
#include "mod_companion_json.h"
#include "mod_rcon_client.h"
#include "mod_logger.h"
#include "mod_features.h" // FeatureId::MySQLMirroring
#include "mod_config.h"    // InjConfig g_cfg — mysqlHost/Port/User/Password/Database

namespace ETUM { extern InjConfig g_cfg; } // [standing convention] no header-level extern

namespace ETUM::companion {

BanRegistry g_companionBans;

namespace {

std::string WideToNarrow(const std::wstring& ws)
{
    std::string out;
    out.reserve(ws.size());
    for (wchar_t c : ws) out.push_back((char)(c & 0x7F));
    return out;
}

std::wstring NarrowToWide(const std::string& s)
{
    return std::wstring(s.begin(), s.end());
}

std::string SerializeRecord(const BanRecord& r)
{
    std::ostringstream o;
    o << "{"
      << "\"steamId\":\"" << json::JsonEscape(WideToNarrow(r.steamId64)) << "\","
      << "\"reason\":\"" << json::JsonEscape(r.reason) << "\","
      << "\"bannedAtMs\":" << r.bannedAtMs << ","
      << "\"expiresAtMs\":" << r.expiresAtMs << ","
      << "\"bannedByName\":\"" << json::JsonEscape(WideToNarrow(r.bannedByName)) << "\","
      << "\"bannedBySteamId\":\"" << json::JsonEscape(WideToNarrow(r.bannedBySteamId)) << "\""
      << "}";
    return o.str();
}

bool ParseRecord(const std::string& line, BanRecord& out)
{
    json::FlatObject obj;
    if (!json::ParseFlatObject(line, obj)) return false;

    std::string steamId = json::GetString(obj, "steamId");
    if (steamId.empty()) return false;

    out.steamId64        = NarrowToWide(steamId);
    out.reason            = json::GetString(obj, "reason");
    out.bannedAtMs         = (uint64_t)json::GetNumber(obj, "bannedAtMs", 0);
    out.expiresAtMs        = (uint64_t)json::GetNumber(obj, "expiresAtMs", 0);
    out.bannedByName       = NarrowToWide(json::GetString(obj, "bannedByName"));
    out.bannedBySteamId    = NarrowToWide(json::GetString(obj, "bannedBySteamId"));
    return true;
}


// ── MySQL Transfer helpers ──────────────────

std::string BanKey(const std::string& steam, uint64_t bannedAt)
{
    return steam + "|" + std::to_string((unsigned long long)bannedAt);
}

// Exact-duplicate identity: steam_id64 + reason + banned_at_ticks.
std::string BanDupKey(const BanRecord& r)
{
    return BanKey(WideToNarrow(r.steamId64), r.bannedAtMs) + "|" + r.reason;
}

// Returns false only if the file doesn't exist; a malformed line is skipped.
bool ReadBansFile(const std::wstring& path, std::vector<BanRecord>& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        if (line.back() == '\r') line.pop_back();
        BanRecord rec;
        if (ParseRecord(line, rec)) out.push_back(rec);
    }
    return true;
}

// Atomic tmp + MoveFileExW, same convention as BanRegistry::persist().
bool WriteBansFile(const std::wstring& path, const std::vector<BanRecord>& recs)
{
    std::wstring tmpPath = path + L".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        for (const auto& r : recs) f << SerializeRecord(r) << "\n";
        if (!f.good()) { f.close(); DeleteFileW(tmpPath.c_str()); return false; }
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Bans] transfer: MoveFileExW failed replacing bans file (err=%lu)", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

// EVERY row in the bans table (not just the newest per player, unlike Load()).
bool LoadAllBanRows(ETUM::mysql::Connection& conn, std::vector<BanRecord>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!conn.Query("SELECT steam_id64, reason, banned_at_ticks, expires_at_ticks, "
                    "banned_by_name, banned_by_steamid FROM bans", &rs))
        return false;
    const auto& cols = rs.columnNames();
    auto idx = [&cols](const char* name) -> size_t {
        for (size_t i = 0; i < cols.size(); ++i) if (cols[i] == name) return i;
        return SIZE_MAX;
    };
    size_t cSteam = idx("steam_id64"), cReason = idx("reason"), cBanned = idx("banned_at_ticks"),
           cExpires = idx("expires_at_ticks"), cByName = idx("banned_by_name"), cBySteam = idx("banned_by_steamid");
    for (const auto& row : rs.rows()) {
        auto getS = [&row](size_t c) { return (c != SIZE_MAX && c < row.size() && row[c].has_value()) ? *row[c] : std::string(); };
        if (cSteam == SIZE_MAX || cSteam >= row.size() || !row[cSteam].has_value()) continue;
        BanRecord rec;
        rec.steamId64 = NarrowToWide(*row[cSteam]);
        rec.reason = getS(cReason);
        std::string banned = getS(cBanned), expires = getS(cExpires);
        rec.bannedAtMs  = banned.empty()  ? 0 : (uint64_t)std::strtoull(banned.c_str(), nullptr, 10);
        rec.expiresAtMs = expires.empty() ? 0 : (uint64_t)std::strtoull(expires.c_str(), nullptr, 10);
        rec.bannedByName    = NarrowToWide(getS(cByName));
        rec.bannedBySteamId = NarrowToWide(getS(cBySteam));
        out.push_back(rec);
    }
    return true;
}

} // anonymous namespace

// ── MySQL ────────────────────────────

bool BanRegistry::useMysql() const
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    return m_mysql.EnsurePing();
}

bool BanRegistry::dbAddBan(const BanRecord& rec)
{
    {
        ETUM::mysql::PreparedStatement ins(m_mysql);
        if (ins.Prepare("INSERT IGNORE INTO players (steam_id64) VALUES (?)")) {
            ins.BindString(WideToNarrow(rec.steamId64));
            ins.Execute();
        }
    }
    // Plain INSERT, not an upsert — each ban is its own row by design (see
    // schema.sql's own comment on why bans keeps multiple rows per
    // steam_id64 rather than one steam_id64-keyed row).
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO bans (steam_id64, reason, banned_at_ticks, expires_at_ticks, "
                     "banned_by_name, banned_by_steamid) VALUES (?, ?, ?, ?, ?, ?)"))
    {
        LOG_WARN("[Bans] dbAddBan prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToNarrow(rec.steamId64));
    st.BindString(rec.reason);
    st.BindInt64((int64_t)rec.bannedAtMs);
    st.BindInt64((int64_t)rec.expiresAtMs);
    st.BindString(WideToNarrow(rec.bannedByName));
    st.BindString(WideToNarrow(rec.bannedBySteamId));
    if (!st.Execute()) {
        LOG_WARN("[Bans] dbAddBan execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool BanRegistry::dbRemoveBan(const std::wstring& steamId64)
{
    // ALL rows for this steamId64 — matching the in-memory map's own
    // `m_bans.erase(it)`, a full erasure, not just the newest row (see
    // schema.sql's own comment on why this isn't a permanent history).
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("DELETE FROM bans WHERE steam_id64 = ?")) {
        LOG_WARN("[Bans] dbRemoveBan prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToNarrow(steamId64));
    if (!st.Execute()) {
        LOG_WARN("[Bans] dbRemoveBan execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return st.AffectedRows() > 0;
}

void BanRegistry::loadFromMysqlLocked()
{
    m_bans.clear();
    // Newest row per steam_id64 only — a self-join on each player's
    // own MAX(banned_at_ticks), so m_bans ends up with exactly the
    // same one-entry-per-banned-player shape the file path has, even
    // though more than one row can exist underneath for a player
    // who's been banned/removed/re-banned without going through
    // RemoveBan in between.
    ETUM::mysql::ResultSet rs;
    bool ok = m_mysql.Query(
        "SELECT b.steam_id64, b.reason, b.banned_at_ticks, b.expires_at_ticks, "
        "b.banned_by_name, b.banned_by_steamid FROM bans b "
        "INNER JOIN (SELECT steam_id64, MAX(banned_at_ticks) AS newest FROM bans GROUP BY steam_id64) latest "
        "ON b.steam_id64 = latest.steam_id64 AND b.banned_at_ticks = latest.newest", &rs);
    if (ok) {
        const auto& cols = rs.columnNames();
        auto idx = [&cols](const char* name) -> size_t {
            for (size_t i = 0; i < cols.size(); ++i) if (cols[i] == name) return i;
            return SIZE_MAX;
        };
        size_t cSteam = idx("steam_id64"), cReason = idx("reason"), cBanned = idx("banned_at_ticks"),
               cExpires = idx("expires_at_ticks"), cByName = idx("banned_by_name"), cBySteam = idx("banned_by_steamid");
        size_t loaded = 0;
        for (const auto& row : rs.rows()) {
            auto getS = [&row](size_t c) { return (c != SIZE_MAX && c < row.size() && row[c].has_value()) ? *row[c] : std::string(); };
            if (cSteam == SIZE_MAX || cSteam >= row.size() || !row[cSteam].has_value()) continue;
            BanRecord rec;
            rec.steamId64 = NarrowToWide(*row[cSteam]);
            rec.reason = getS(cReason);
            std::string banned = getS(cBanned), expires = getS(cExpires);
            rec.bannedAtMs = banned.empty() ? 0 : (uint64_t)std::strtoull(banned.c_str(), nullptr, 10);
            rec.expiresAtMs = expires.empty() ? 0 : (uint64_t)std::strtoull(expires.c_str(), nullptr, 10);
            rec.bannedByName = NarrowToWide(getS(cByName));
            rec.bannedBySteamId = NarrowToWide(getS(cBySteam));
            m_bans[rec.steamId64] = rec;
            ++loaded;
        }
        LOG_DIAG("[Bans] Loaded %zu ban record(s) from MySQL", loaded);
    } else {
        LOG_WARN("[Bans] MySQL ban query failed");
    }
}

bool BanRegistry::Load(const std::wstring& ndjsonPath)
{
    std::unique_lock lock(m_mtx);
    m_path = ndjsonPath;
    m_bans.clear();

    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host = ETUM::g_cfg.mysqlHost; cfg.port = ETUM::g_cfg.mysqlPort; cfg.user = ETUM::g_cfg.mysqlUser;
        cfg.password = ETUM::g_cfg.mysqlPassword; cfg.database = ETUM::g_cfg.mysqlDatabase;
        if (!m_mysql.Connect(cfg)) {
            LOG_WARN("[Bans] mysql_mirroring is on but the initial MySQL connect failed — "
                "will keep retrying on each call until it comes up (replace-not-mirror, no file "
                "fallback while it's down, same as every other registry).");
        }
    }

    if (useMysql()) {
        loadFromMysqlLocked();
        return true;
    }

    std::ifstream f(ndjsonPath, std::ios::binary);
    if (!f.is_open()) {
        // No file yet is a normal, successful "zero bans" state — same
        // contract as AdminRegistry::Reload for a Game.ini with no
        // AdminsSteamIDs.
        LOG_DIAG("[Bans] bans.ndjson not found (yet) — starting with 0 bans");
        return true;
    }

    std::string line;
    size_t loaded = 0;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        BanRecord rec;
        if (ParseRecord(line, rec)) {
            m_bans[rec.steamId64] = rec;
            ++loaded;
        }
        else {
            LOG_WARN("[Bans] skipping malformed line in bans.ndjson");
        }
    }
    LOG_DIAG("[Bans] Loaded %zu ban record(s) from %ls", loaded, ndjsonPath.c_str());
    return true;
}

bool BanRegistry::persist()
{
    // Caller already holds m_mtx (unique lock) — see AddBan/RemoveBan.
    if (m_path.empty()) return false;

    std::wstring tmpPath = m_path + L".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        for (const auto& [steamId, rec] : m_bans) {
            f << SerializeRecord(rec) << "\n";
        }
    }
    // Atomic replace — same convention as IniReader::save().
    if (!MoveFileExW(tmpPath.c_str(), m_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Bans] MoveFileExW failed replacing bans.ndjson (err=%lu)", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool BanRegistry::AddBan(const std::wstring& steamId64, const std::string& reason, uint64_t durationMinutes,
    const std::wstring& byName, const std::wstring& bySteamId)
{
    std::unique_lock lock(m_mtx);

    BanRecord rec;
    rec.steamId64      = steamId64;
    rec.reason         = reason;
    rec.bannedAtMs      = (uint64_t)GetTickCount64(); // relative process-uptime tick, same scale used for expiry math below — not a wall-clock timestamp, matches this project's existing GetTickCount64() convention elsewhere (e.g. CompanionSession::lastActivityMs)
    rec.expiresAtMs     = (durationMinutes == 0) ? 0 : rec.bannedAtMs + (durationMinutes * 60ULL * 1000ULL);
    rec.bannedByName    = byName;
    rec.bannedBySteamId = bySteamId;

    m_bans[steamId64] = rec;
    bool ok = useMysql() ? dbAddBan(rec) : persist();
    LOG_DIAG("[Bans] Added ban for %ls (durationMin=%llu persist=%d)",
        steamId64.c_str(), (unsigned long long)durationMinutes, (int)ok);
    return ok;
}

bool BanRegistry::RemoveBan(const std::wstring& steamId64)
{
    std::unique_lock lock(m_mtx);
    auto it = m_bans.find(steamId64);
    if (it == m_bans.end()) return false;
    m_bans.erase(it);
    return useMysql() ? dbRemoveBan(steamId64) : persist();
}

bool BanRegistry::IsBanned(const std::wstring& steamId64, std::string& outReason) const
{
    // Lazy-expiry check only (no map mutation under the shared lock) — see
    // header for why a stale expired-but-still-on-disk entry is
    // harmless.
    std::shared_lock lock(m_mtx);
    auto it = m_bans.find(steamId64);
    if (it == m_bans.end()) return false;

    const BanRecord& rec = it->second;
    if (rec.expiresAtMs != 0 && GetTickCount64() >= rec.expiresAtMs) {
        return false; // expired
    }
    outReason = rec.reason;
    return true;
}

std::vector<BanRecord> BanRegistry::ListBans() const
{
    std::shared_lock lock(m_mtx);
    std::vector<BanRecord> out;
    out.reserve(m_bans.size());
    for (const auto& [steamId, rec] : m_bans) out.push_back(rec);
    return out;
}

// ── MySQL Transfer ────────────────────────────

void BanRegistry::TransferCount(ETUM::transfer::Counts& out) const
{
    std::shared_lock lock(m_mtx);
    if (!m_path.empty()) {
        std::vector<BanRecord> v;
        out.file = ReadBansFile(m_path, v) ? (int64_t)v.size() : 0;
    }
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring) && m_mysql.EnsurePing()) {
        ETUM::mysql::ResultSet rs;
        if (m_mysql.Query("SELECT COUNT(*) AS c FROM bans", &rs)) {
            auto c = rs.firstRow("c");
            out.mysql = c ? (int64_t)std::strtoll(c->c_str(), nullptr, 10) : 0;
        }
    }
}

void BanRegistry::Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    std::unique_lock lock(m_mtx);

    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        o.Fatal("MySQL mirroring is off — turn it on in feature_toggle.ini first.");
        return;
    }
    if (!m_mysql.EnsurePing()) { o.Fatal("Could not reach the MySQL server."); return; }
    if (m_path.empty())        { o.Fatal("The bans file path isn't initialised yet."); return; }

    std::vector<BanRecord> dbRows;
    if (!LoadAllBanRows(m_mysql, dbRows)) { o.Fatal("Could not read the bans table."); return; }

    std::vector<BanRecord> fileRows;
    ReadBansFile(m_path, fileRows); // a missing file is just "no file bans"

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        std::unordered_set<std::string> have, playersWithRows;
        for (const auto& d : dbRows) { have.insert(BanDupKey(d)); playersWithRows.insert(WideToNarrow(d.steamId64)); }

        for (const auto& r : fileRows) {
            const std::string steam = WideToNarrow(r.steamId64);
            const std::string key = BanKey(steam, r.bannedAtMs);
            if (have.count(BanDupKey(r))) { o.Identical(key); continue; }

            const bool playerAlreadyBanned = playersWithRows.count(steam) > 0;
            if (dbAddBan(r)) {
                have.insert(BanDupKey(r));
                playersWithRows.insert(steam);
                if (playerAlreadyBanned) {
                    o.Merged(key);
                    LOG_WARN("[Bans] transfer: %s already had a ban in MySQL — added the file's ban alongside it. "
                             "banned_at_ticks is per-process uptime, so which of the two Load() treats as 'newest' "
                             "is arbitrary across servers.", steam.c_str());
                } else {
                    o.Moved(key);
                }
            } else {
                o.Fail("ban for " + steam + ": the database write failed");
            }
        }
        loadFromMysqlLocked(); // DB is the live source in this mode — refresh the in-memory cache
        return;
    }

    // MysqlToFile — the file holds ONE ban per player (m_bans' own shape), so only each
    // player's newest row is carried; see TransferDeleteSource for what that means on delete.
    std::unordered_map<std::string, size_t> newestIdx; // steam -> index into dbRows
    for (size_t i = 0; i < dbRows.size(); ++i) {
        const std::string steam = WideToNarrow(dbRows[i].steamId64);
        auto it = newestIdx.find(steam);
        if (it == newestIdx.end() || dbRows[i].bannedAtMs > dbRows[it->second].bannedAtMs) newestIdx[steam] = i;
    }

    std::unordered_map<std::string, const BanRecord*> fileBySteam;
    for (const auto& r : fileRows) fileBySteam[WideToNarrow(r.steamId64)] = &r;

    std::vector<std::pair<BanRecord, std::string>> toAdd;
    for (const auto& [steam, i] : newestIdx) {
        const BanRecord& r = dbRows[i];
        const std::string key = BanKey(steam, r.bannedAtMs);
        auto fit = fileBySteam.find(steam);
        if (fit == fileBySteam.end()) { toAdd.emplace_back(r, key); continue; }
        if (BanDupKey(*fit->second) == BanDupKey(r)) o.Identical(key);
        else o.Skip("player " + steam + " already has a different ban in the files "
                    "(the file format holds one ban per player, so the two can't be combined)");
    }

    if (!toAdd.empty()) {
        std::vector<BanRecord> all = fileRows;
        for (const auto& [r, key] : toAdd) all.push_back(r);
        if (!WriteBansFile(m_path, all)) {
            // Nothing was saved — don't report anything as moved. Identical/skip entries
            // already recorded above are still accurate, but the group as a whole failed.
            o.Fatal("Could not write the bans file.");
            return;
        }
        for (const auto& [r, key] : toAdd) o.Moved(key);
    }
}

size_t BanRegistry::TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    std::unique_lock lock(m_mtx);
    size_t removed = 0;

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        // Source = the file. Remove only the entries that were carried over.
        if (m_path.empty()) return 0;
        std::unordered_set<std::string> gone(keys.begin(), keys.end());
        std::vector<BanRecord> fileRows, keep;
        if (!ReadBansFile(m_path, fileRows)) return 0;
        for (const auto& r : fileRows) {
            if (gone.count(BanKey(WideToNarrow(r.steamId64), r.bannedAtMs))) ++removed;
            else keep.push_back(r);
        }
        if (removed > 0 && !WriteBansFile(m_path, keep)) {
            LOG_WARN("[Bans] transfer: could not rewrite the bans file after source delete — nothing removed");
            return 0;
        }
        return removed;
    }

    // Source = MySQL. Deletes EVERY row for each transferred player (not just the carried-over
    // newest one): file mode holds one ban per player, and RemoveBan() already erases all of a
    // player's rows. Leaving an older superseded row behind would let Load()'s "newest per
    // player" quietly resurrect it as the active ban once the newest row is gone.
    if (!m_mysql.EnsurePing()) return 0;
    std::unordered_set<std::string> seen;
    for (const auto& key : keys) {
        const std::string steam = key.substr(0, key.find('|'));
        if (steam.empty() || !seen.insert(steam).second) continue;
        ETUM::mysql::PreparedStatement st(m_mysql);
        if (!st.Prepare("DELETE FROM bans WHERE steam_id64 = ?")) continue;
        st.BindString(steam);
        if (st.Execute() && st.AffectedRows() > 0) ++removed;
    }
    loadFromMysqlLocked();
    return removed;
}

void BanRegistry::QueueAsyncKick(const std::wstring& steamId64, const std::string& reason)
{
    std::string steamIdA = WideToNarrow(steamId64);
    std::thread([steamIdA, reason]() {
        std::string err;
        if (!ETUM::rcon::g_rconClient.KickPlayer(steamIdA, reason, err)) {
            LOG_WARN("[Bans] Async RCON kick failed for %s: %s (reason=%s)",
                steamIdA.c_str(), err.c_str(), reason.c_str());
        }
        else {
            LOG_DIAG("[Bans] Async RCON kick sent for %s (reason=%s)", steamIdA.c_str(), reason.c_str());
        }
    }).detach();
}

} // namespace ETUM::companion
