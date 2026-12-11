// ============================================================
// PURPOSE: mod_party.h implementation.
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
#include <map>
#include <unordered_set>

#include "mod_party.h"
#include "mod_companion_json.h"
#include "mod_logger.h"
#include "mod_features.h" // FeatureId::MySQLMirroring
#include "mod_config.h"    // InjConfig g_cfg — mysqlHost/Port/User/Password/Database

namespace ETUM { extern InjConfig g_cfg; } // [standing convention] no header-level extern

namespace ETUM::companion {

PartyCodeStore g_partyCodes;

namespace {

// Same "8-bit-safe, SteamID64s/party codes are always plain ASCII"
// narrowing this project's other small registries use (see
// mod_companion_bans.cpp's WideToNarrow) — deliberately not a real
// UTF-8 codec, party codes are meant to be short ASCII tags players type
// at each other ("we'll use ABC123"), not free-form display text.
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


// ── MySQL Transfer helpers ──────────────────

// Returns false only if the file doesn't exist / won't parse.
bool ReadPartyFile(const std::wstring& path, std::map<std::string, std::string>& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string content = ss.str();
    if (content.empty()) return true;
    json::FlatObject obj;
    if (!json::ParseFlatObject(content, obj)) {
        LOG_WARN("[Party] transfer: party_codes.json exists but failed to parse — treating as unreadable");
        return false;
    }
    for (const auto& [steamId, code] : obj)
        if (!steamId.empty() && !code.empty()) out[steamId] = code;
    return true;
}

// Atomic tmp + MoveFileExW — same output shape as PartyCodeStore::persist().
bool WritePartyFile(const std::wstring& path, const std::map<std::string, std::string>& codes)
{
    std::wstring tmpPath = path + L".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f << "{";
        bool first = true;
        for (const auto& [steamId, code] : codes) {
            if (!first) f << ",";
            first = false;
            f << "\"" << json::JsonEscape(steamId) << "\":\"" << json::JsonEscape(code) << "\"";
        }
        f << "}";
        if (!f.good()) { f.close(); DeleteFileW(tmpPath.c_str()); return false; }
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Party] transfer: MoveFileExW failed replacing party_codes.json (err=%lu)", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool ReadPartyRows(ETUM::mysql::Connection& conn, std::map<std::string, std::string>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!conn.Query("SELECT steam_id64, code FROM player_party_codes", &rs)) return false;
    const auto& cols = rs.columnNames();
    size_t cSteam = SIZE_MAX, cCode = SIZE_MAX;
    for (size_t i = 0; i < cols.size(); ++i) {
        if (cols[i] == "steam_id64") cSteam = i;
        else if (cols[i] == "code") cCode = i;
    }
    if (cSteam == SIZE_MAX || cCode == SIZE_MAX) return false;
    for (const auto& row : rs.rows())
        if (cSteam < row.size() && cCode < row.size() && row[cSteam].has_value() && row[cCode].has_value())
            out[*row[cSteam]] = *row[cCode];
    return true;
}

} // anonymous namespace

// ── MySQL ────────────────────────────

bool PartyCodeStore::useMysql() const
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    return m_mysql.EnsurePing();
}

bool PartyCodeStore::dbSetCode(const std::wstring& steamId64, const std::wstring& code)
{
    // INSERT IGNORE rather than a full dbEnsurePlayerRow round trip — a
    // player setting a party code is, by construction, already connected
    // and already has a players row from PlayerStore's own flow; this is
    // just a cheap defensive guard against the FK, same spirit as
    // dbEnsurePlayerRow elsewhere, inlined since it's only needed here.
    {
        ETUM::mysql::PreparedStatement ins(m_mysql);
        if (ins.Prepare("INSERT IGNORE INTO players (steam_id64) VALUES (?)")) {
            ins.BindString(WideToNarrow(steamId64));
            ins.Execute();
        }
    }
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_party_codes (steam_id64, code) VALUES (?, ?) "
                     "ON DUPLICATE KEY UPDATE code = VALUES(code)"))
    {
        LOG_WARN("[Party] dbSetCode prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToNarrow(steamId64));
    st.BindString(WideToNarrow(code));
    if (!st.Execute()) {
        LOG_WARN("[Party] dbSetCode execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PartyCodeStore::dbClearCode(const std::wstring& steamId64)
{
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("DELETE FROM player_party_codes WHERE steam_id64 = ?")) {
        LOG_WARN("[Party] dbClearCode prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToNarrow(steamId64));
    if (!st.Execute()) {
        LOG_WARN("[Party] dbClearCode execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

void PartyCodeStore::loadFromMysqlLocked()
{
    m_codes.clear();
    ETUM::mysql::ResultSet rs;
    if (m_mysql.Query("SELECT steam_id64, code FROM player_party_codes", &rs)) {
        const auto& cols = rs.columnNames();
        size_t cSteam = SIZE_MAX, cCode = SIZE_MAX;
        for (size_t i = 0; i < cols.size(); ++i) {
            if (cols[i] == "steam_id64") cSteam = i;
            else if (cols[i] == "code") cCode = i;
        }
        if (cSteam != SIZE_MAX && cCode != SIZE_MAX) {
            for (const auto& row : rs.rows()) {
                if (cSteam < row.size() && cCode < row.size() && row[cSteam].has_value() && row[cCode].has_value())
                    m_codes[NarrowToWide(*row[cSteam])] = NarrowToWide(*row[cCode]);
            }
        }
    }
    LOG_DIAG("[Party] Loaded %zu party code(s) from MySQL", m_codes.size());
}

bool PartyCodeStore::Load(const std::wstring& path)
{
    std::lock_guard<std::mutex> lock(m_mtx);
    m_path = path;
    m_codes.clear();

    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host = ETUM::g_cfg.mysqlHost; cfg.port = ETUM::g_cfg.mysqlPort; cfg.user = ETUM::g_cfg.mysqlUser;
        cfg.password = ETUM::g_cfg.mysqlPassword; cfg.database = ETUM::g_cfg.mysqlDatabase;
        if (!m_mysql.Connect(cfg)) {
            LOG_WARN("[Party] mysql_mirroring is on but the initial MySQL connect failed — "
                "will keep retrying on each call until it comes up (replace-not-mirror, no file "
                "fallback while it's down, same as every other registry).");
        }
    }

    if (useMysql()) {
        loadFromMysqlLocked();
        return true;
    }

    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        LOG_DIAG("[Party] party_codes.json not found (yet) — starting with 0 party codes");
        return true;
    }

    std::ostringstream ss;
    ss << f.rdbuf();
    std::string content = ss.str();

    json::FlatObject obj;
    if (!content.empty() && !json::ParseFlatObject(content, obj)) {
        LOG_WARN("[Party] party_codes.json exists but failed to parse — starting with 0 party codes "
            "rather than risk half-loading a corrupt file");
        return true;
    }

    for (const auto& [steamId, code] : obj) {
        if (steamId.empty() || code.empty()) continue;
        m_codes[NarrowToWide(steamId)] = NarrowToWide(code);
    }
    LOG_DIAG("[Party] Loaded %zu party code(s) from %ls", m_codes.size(), path.c_str());
    return true;
}

bool PartyCodeStore::persist()
{
    // Caller already holds m_mtx — see SetCode/ClearCode.
    if (m_path.empty()) return false;

    std::wstring tmpPath = m_path + L".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f << "{";
        bool first = true;
        for (const auto& [steamId, code] : m_codes) {
            if (!first) f << ",";
            first = false;
            f << "\"" << json::JsonEscape(WideToNarrow(steamId)) << "\":\""
              << json::JsonEscape(WideToNarrow(code)) << "\"";
        }
        f << "}";
    }
    // Atomic replace — same convention as BanRegistry::persist/IniReader::save.
    if (!MoveFileExW(tmpPath.c_str(), m_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Party] MoveFileExW failed replacing party_codes.json (err=%lu)", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool PartyCodeStore::SetCode(const std::wstring& steamId64, const std::wstring& code)
{
    if (steamId64.empty() || code.empty()) return false;
    std::lock_guard<std::mutex> lock(m_mtx);
    m_codes[steamId64] = code;
    if (useMysql()) return dbSetCode(steamId64, code);
    return persist();
}

void PartyCodeStore::ClearCode(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lock(m_mtx);
    if (m_codes.erase(steamId64) == 0) return;
    if (useMysql()) { dbClearCode(steamId64); return; }
    persist();
}

std::wstring PartyCodeStore::GetCode(const std::wstring& steamId64) const
{
    std::lock_guard<std::mutex> lock(m_mtx);
    auto it = m_codes.find(steamId64);
    return it != m_codes.end() ? it->second : std::wstring();
}

// ── MySQL Transfer ────────────────────────────

void PartyCodeStore::TransferCount(ETUM::transfer::Counts& out) const
{
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_path.empty()) {
        std::map<std::string, std::string> f;
        out.file = ReadPartyFile(m_path, f) ? (int64_t)f.size() : 0;
    }
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring) && m_mysql.EnsurePing()) {
        std::map<std::string, std::string> d;
        if (ReadPartyRows(m_mysql, d)) out.mysql = (int64_t)d.size();
    }
}

void PartyCodeStore::Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    std::lock_guard<std::mutex> lock(m_mtx);

    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        o.Fatal("MySQL mirroring is off — turn it on in feature_toggle.ini first.");
        return;
    }
    if (!m_mysql.EnsurePing()) { o.Fatal("Could not reach the MySQL server."); return; }
    if (m_path.empty())        { o.Fatal("The party codes file path isn't initialised yet."); return; }

    std::map<std::string, std::string> fileCodes, dbCodes;
    ReadPartyFile(m_path, fileCodes); // missing file == no file-side codes
    if (!ReadPartyRows(m_mysql, dbCodes)) { o.Fatal("Could not read the party codes table."); return; }

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        for (const auto& [steam, code] : fileCodes) {
            auto it = dbCodes.find(steam);
            if (it != dbCodes.end()) {
                if (it->second == code) o.Identical(steam);
                else o.Skip("player " + steam + ": files have code '" + code + "', MySQL has '" + it->second + "'");
                continue;
            }
            if (dbSetCode(NarrowToWide(steam), NarrowToWide(code))) o.Moved(steam);
            else o.Fail("player " + steam + ": the database write failed");
        }
        loadFromMysqlLocked(); // DB is the live source in this mode — refresh the in-memory cache
        return;
    }

    // MysqlToFile
    std::map<std::string, std::string> merged = fileCodes;
    std::vector<std::string> added;
    for (const auto& [steam, code] : dbCodes) {
        auto it = fileCodes.find(steam);
        if (it != fileCodes.end()) {
            if (it->second == code) o.Identical(steam);
            else o.Skip("player " + steam + ": MySQL has code '" + code + "', files have '" + it->second + "'");
            continue;
        }
        merged[steam] = code;
        added.push_back(steam);
    }
    if (!added.empty()) {
        if (!WritePartyFile(m_path, merged)) { o.Fatal("Could not write the party codes file."); return; }
        for (const auto& steam : added) o.Moved(steam);
    }
}

size_t PartyCodeStore::TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    std::lock_guard<std::mutex> lock(m_mtx);
    size_t removed = 0;

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        if (m_path.empty()) return 0;
        std::map<std::string, std::string> f;
        if (!ReadPartyFile(m_path, f)) return 0;
        for (const auto& k : keys) removed += f.erase(k);
        if (removed > 0 && !WritePartyFile(m_path, f)) {
            LOG_WARN("[Party] transfer: could not rewrite the party codes file after source delete — nothing removed");
            return 0;
        }
        return removed;
    }

    if (!m_mysql.EnsurePing()) return 0;
    for (const auto& k : keys) {
        ETUM::mysql::PreparedStatement st(m_mysql);
        if (!st.Prepare("DELETE FROM player_party_codes WHERE steam_id64 = ?")) continue;
        st.BindString(k);
        if (st.Execute() && st.AffectedRows() > 0) ++removed;
    }
    loadFromMysqlLocked();
    return removed;
}

} // namespace ETUM::companion
