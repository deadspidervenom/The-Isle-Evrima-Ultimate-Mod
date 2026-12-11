// ============================================================
// PURPOSE:
//          Player-data groups for the Transfer page. Reads mod_data_transfer.h's
//          AI notes first — this file only supplies each group's count/transfer/
//          deleteSource, never the framework.
//
// Notes:
//   One Transfer-page group per dataset, each keyed by player
//   (Outcome keys = steamId64). Merge rules, decided after reading
//   mod_player_store.cpp and mod_companion_points.h (handoff had
//   flagged this as "needs its own review pass"):
//
//     player_points     MERGES. points_ledger is append-only, so events the
//                       destination lacks are added (multiset diff on
//                       ts|source|delta|balance|reason — a repeat run adds
//                       nothing). The player's balance and per-source totals
//                       (point_totals — a running rollup of the same grants,
//                       see mod_companion_points.h's PointTotalsCache) then
//                       grow by EXACTLY the deltas of the events added.
//                       Never copied over, so nothing is overwritten and the
//                       operation is idempotent. If the destination has no
//                       points data at all, everything is copied as-is.
//                       KNOWN CAVEAT: each ledger row's "balance" is the
//                       running balance on the side it was written; rows
//                       merged in from the other side keep their original
//                       value, so the merged ledger's balance column is not
//                       one continuous running total. Only the player's
//                       actual balance (players.points / player_data.json)
//                       is kept consistent.
//     player_profiles   MERGES where sensible: blank fields are filled; the
//                       side with the newer last_seen supplies display name
//                       and IP; credential fields (mumble/machine hash, hash
//                       source, admin flag) that DISAGREE skip that player.
//                       Points live in the points group, not here.
//     playtime, watchtime, dino storage, skins, camera curves
//                       NO MERGE (overwrite-shaped: each is one record that is
//                       always blind-overwritten). Different on each side =>
//                       skipped and reported; structurally equal => identical.
//     sessions, chat    MERGE (append-only logs): events the destination lacks
//                       are added; a log file with any unreadable line is
//                       left alone entirely (reported) so nothing is lost on
//                       a later delete-source. Chat file lines are
//                       "[ts] [mode] [ADMIN] name: text" — a Steam name that
//                       itself contains ": " would be split wrongly when
//                       moving file->MySQL (dedup still works, it keys on
//                       the whole line).
//   Delete-source for player_profiles removes only the profile
//   fields, never the points the same file may still hold; for
//   player_points only the points field + ledger + totals. MySQL ->
//   files profile transfers never offer a delete (the players row is
//   referenced by every other table).
//   Live gameplay writes keep arriving through PlayerStore's write
//   queue while a transfer runs; this code does not pause it. Run
//   transfers while the server is quiet if exactness matters.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <map>

#include "mod_player_store.h"
#include "mod_data_transfer.h"
#include "mod_companion_json.h"
#include "mod_features.h"
#include "mod_logger.h"

namespace ETUM {

namespace cj = ETUM::companion::json;
using ETUM::transfer::Counts;
using ETUM::transfer::Direction;
using ETUM::transfer::Outcome;

namespace {

std::string Utf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring Steam(const std::string& s) { return std::wstring(s.begin(), s.end()); } // steamId64 is plain ASCII digits

// "2026-10-03 14:19:00.000" -> "2026-10-03T14:19:00Z" (the one shape PlayerStore's UtcNow writes).
std::string MySqlToIso(const std::string& t)
{
    if (t.size() < 19) return {};
    return t.substr(0, 10) + "T" + t.substr(11, 8) + "Z";
}

// All lines of a file, no size cap (chat logs can exceed readFileUtf8's 8 MB limit). Returns false if the
// file doesn't exist. Blank lines dropped, trailing \r trimmed.
bool ReadLines(const std::wstring& path, std::vector<std::string>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.push_back(std::move(line));
    }
    return true;
}

bool FileExists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// ── tolerant flat reader for player_data.json (pretty-printed, one "key": value per line) ──
std::string Unescape(const std::string& raw)
{
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 1 >= raw.size()) { out.push_back(raw[i]); continue; }
        char c = raw[++i];
        switch (c) {
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'u':
            if (i + 4 < raw.size()) {
                unsigned v = (unsigned)strtoul(raw.substr(i + 1, 4).c_str(), nullptr, 16);
                if (v < 0x80) out.push_back((char)v);
                else if (v < 0x800) { out.push_back((char)(0xC0 | (v >> 6))); out.push_back((char)(0x80 | (v & 0x3F))); }
                else { out.push_back((char)(0xE0 | (v >> 12))); out.push_back((char)(0x80 | ((v >> 6) & 0x3F))); out.push_back((char)(0x80 | (v & 0x3F))); }
                i += 4;
            }
            break;
        default: out.push_back(c); break; // \" \\ \/
        }
    }
    return out;
}

// key -> value, strings unescaped (no quotes), literals (numbers/bools) as their raw text.
std::vector<std::pair<std::string, std::string>> ParseFlatFields(const std::string& json)
{
    std::vector<std::pair<std::string, std::string>> out;
    size_t i = json.find('{');
    if (i == std::string::npos) return out;
    ++i;
    while (i < json.size() && json[i] != '}') {
        while (i < json.size() && (json[i] == ' ' || json[i] == '\n' || json[i] == '\r' || json[i] == '\t' || json[i] == ',')) ++i;
        if (i >= json.size() || json[i] == '}') break;
        if (json[i] != '"') { ++i; continue; }
        size_t ks = ++i;
        size_t ke = json.find('"', ks);
        if (ke == std::string::npos) break;
        std::string key = json.substr(ks, ke - ks);
        i = ke + 1;
        while (i < json.size() && (json[i] == ' ' || json[i] == ':')) ++i;
        std::string value;
        if (i < json.size() && json[i] == '"') {
            ++i;
            std::string raw;
            while (i < json.size() && json[i] != '"') {
                if (json[i] == '\\' && i + 1 < json.size()) { raw.push_back(json[i]); raw.push_back(json[i + 1]); i += 2; continue; }
                raw.push_back(json[i]); ++i;
            }
            ++i;
            value = Unescape(raw);
        } else {
            size_t vs = i;
            while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != '\n') ++i;
            value = json.substr(vs, i - vs);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\r' || value.back() == '\n')) value.pop_back();
        }
        out.emplace_back(std::move(key), std::move(value));
    }
    return out;
}

std::string FieldOf(const std::vector<std::pair<std::string, std::string>>& f, const char* key)
{
    for (const auto& kv : f) if (kv.first == key) return kv.second;
    return {};
}

// ── profile ──
struct Profile {
    std::string name, lastSeen, mumble, machine, hashSrc, ip; // lastSeen ISO
    bool isAdmin = false;
};

std::string ProfileJson(const Profile& p)
{
    std::string j = "{";
    bool first = true;
    auto add = [&](const char* k, const std::string& v) {
        if (v.empty()) return;
        if (!first) j += ",";
        first = false;
        j += std::string("\"") + k + "\":\"" + cj::JsonEscape(v) + "\"";
    };
    add("displayName", p.name);
    if (!first) j += ",";
    first = false;
    j += std::string("\"isAdminCred\":") + (p.isAdmin ? "true" : "false");
    add("lastSeen", p.lastSeen);
    add("mumbleHash", p.mumble);
    add("machineHash", p.machine);
    add("hashSource", p.hashSrc);
    add("lastKnownIp", p.ip);
    j += "}";
    return j;
}

// ── ledger ──
struct LedgerEv { std::string ts, source, reason; int64_t delta = 0, balance = 0; };

std::string LedgerKey(const LedgerEv& e)
{
    return e.ts + "|" + e.source + "|" + std::to_string(e.delta) + "|" + std::to_string(e.balance) + "|" + e.reason;
}
std::string LedgerLine(const LedgerEv& e)
{
    return "{\"ts\":\"" + cj::JsonEscape(e.ts) + "\",\"source\":\"" + cj::JsonEscape(e.source) + "\",\"delta\":" +
           std::to_string(e.delta) + ",\"balance\":" + std::to_string(e.balance) + ",\"reason\":\"" + cj::JsonEscape(e.reason) + "\"}";
}
std::string TotalsJson(const std::map<std::string, int64_t>& m)
{
    std::string j = "{";
    bool first = true;
    for (const auto& [k, v] : m) {
        if (!first) j += ",";
        first = false;
        j += "\"" + cj::JsonEscape(k) + "\":" + std::to_string(v);
    }
    return j + "}";
}

struct PointsData {
    int64_t balance = 0;
    std::vector<LedgerEv> events;
    std::map<std::string, int64_t> totals;
    bool Has() const { return balance != 0 || !events.empty() || !totals.empty(); }
};

// Generic log event (sessions / chat): `key` identifies it for dedup, `line` is what a file stores, plus the
// structured fields a DB insert needs.
struct LogEv {
    std::string key, line, ts;
    // chat fields
    std::string name, mode, text;
    bool isAdmin = false;
};

// Makes duplicates within ONE side distinct (nth occurrence) so a multiset diff is exact.
void NumberDuplicates(std::vector<LogEv>& evs)
{
    std::unordered_map<std::string, int> seen;
    for (auto& e : evs) e.key += "#" + std::to_string(seen[e.key]++);
}

std::string ChatLine(const std::string& ts, const std::string& mode, bool admin, const std::string& name, const std::string& text)
{
    std::string line = "[" + ts + "] [" + mode + "]";
    if (admin) line += " [ADMIN]";
    return line + " " + name + ": " + text;
}

bool ParseChatLine(const std::string& line, LogEv& e)
{
    if (line.size() < 8 || line[0] != '[') return false;
    size_t p = line.find(']');
    if (p == std::string::npos || p + 2 >= line.size() || line[p + 1] != ' ' || line[p + 2] != '[') return false;
    size_t q = line.find(']', p + 2);
    if (q == std::string::npos || q + 1 >= line.size() || line[q + 1] != ' ') return false;
    e.ts = line.substr(1, p - 1);
    e.mode = line.substr(p + 3, q - (p + 3));
    size_t pos = q + 2;
    e.isAdmin = false;
    if (line.compare(pos, 8, "[ADMIN] ") == 0) { e.isAdmin = true; pos += 8; }
    size_t colon = line.find(": ", pos);
    if (colon == std::string::npos) return false;
    e.name = line.substr(pos, colon - pos);
    e.text = line.substr(colon + 2);
    e.line = line;
    e.key = line; // whole display line — robust against names that contain ": "
    return !e.ts.empty();
}

} // anonymous namespace

// ============================================================================
struct PlayerStoreTransfer {
    PlayerStore& ps;
    explicit PlayerStoreTransfer(PlayerStore& p) : ps(p) {}

    // ── dataset catalogue ───────────────────────────────────────────────
    enum class Kind { Points, Profiles, Blob, Sessions, Chat };
    enum class BlobKind { Payload, Playtime, DinoStorage };
    struct Spec { const char* id; const char* label; const char* description; Kind kind;
                  const wchar_t* fileName; const char* table; BlobKind blobKind; };

    static const std::vector<Spec>& Specs()
    {
        static const std::vector<Spec> s = {
            { "player_points", "Player points",
              "Merges: ledger entries the destination lacks are added, and the balance and per-source totals grow by exactly those entries. "
              "A balance with no ledger history to explain it is skipped and reported.",
              Kind::Points, L"", "", BlobKind::Payload },
            { "player_profiles", "Player profiles",
              "Merges: blank fields are filled and the newer name/IP/last-seen wins; players whose credentials (hashes, admin flag) disagree are skipped and reported.",
              Kind::Profiles, L"player_data.json", "players", BlobKind::Payload },
            { "player_playtime", "Playtime",
              "No merge: a player with different playtime on each side is skipped and reported.",
              Kind::Blob, L"playtime.json", "player_playtime", BlobKind::Playtime },
            { "player_watchtime", "Watch time",
              "No merge: a player with different watch time on each side is skipped and reported.",
              Kind::Blob, L"watchtime.json", "player_watchtime", BlobKind::Payload },
            { "player_dino_storage", "Dino storage slots",
              "No merge: a player with a different slot count on each side is skipped and reported.",
              Kind::Blob, L"dino_storage.json", "player_dino_storage", BlobKind::DinoStorage },
            { "player_skins", "Player skins",
              "No merge: a player with different skins on each side is skipped and reported.",
              Kind::Blob, L"skins.json", "player_skins", BlobKind::Payload },
            { "player_camera_curves", "Camera curves",
              "No merge: a player with different camera curves on each side is skipped and reported.",
              Kind::Blob, L"camera_curves.json", "player_camera_curves", BlobKind::Payload },
            { "player_sessions", "Session history",
              "Merges: events the destination lacks are added; identical events are never duplicated.",
              Kind::Sessions, L"sessions.ndjson", "player_sessions", BlobKind::Payload },
            { "player_chat", "Chat log",
              "Merges: lines the destination lacks are added; identical lines are never duplicated.",
              Kind::Chat, L"chat_log.txt", "player_chat_log", BlobKind::Payload },
        };
        return s;
    }
    static const Spec* Find(const std::string& id)
    {
        for (const auto& sp : Specs()) if (id == sp.id) return &sp;
        return nullptr;
    }

    // ── common ──────────────────────────────────────────────────────────
    bool Ready(Outcome& o)
    {
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
            o.Fatal("MySQL mirroring is off — turn it on in feature_toggle.ini first.");
            return false;
        }
        if (!ps.useMysql()) { o.Fatal("Could not reach the MySQL server."); return false; }
        if (ps.m_playersDir.empty()) { o.Fatal("The players folder path isn't initialised yet."); return false; }
        return true;
    }

    std::wstring PlayerDir(const std::wstring& steam) const { return ps.m_playersDir + L"\\" + steam; }

    std::vector<std::wstring> FileSteams() const
    {
        std::vector<std::wstring> out;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((ps.m_playersDir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return out;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            out.push_back(n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return out;
    }

    // Runs a query returning steam ids in column 0. Returns false on query failure.
    bool QuerySteams(const std::string& sql, std::vector<std::wstring>& out) const
    {
        ETUM::mysql::ResultSet rs;
        if (!ps.m_mysql.Query(sql, &rs)) return false;
        for (const auto& row : rs.rows())
            if (!row.empty() && row[0].has_value()) out.push_back(Steam(*row[0]));
        return true;
    }

    bool DbExec(const std::string& sql, const std::string& steam) const
    {
        ETUM::mysql::PreparedStatement st(ps.m_mysql);
        if (!st.Prepare(sql)) return false;
        st.BindString(steam);
        return st.Execute();
    }

    // ── counts ──────────────────────────────────────────────────────────
    void Count(const Spec& sp, Counts& c)
    {
        if (!ps.m_playersDir.empty()) {
            int64_t n = 0;
            for (const auto& steam : FileSteams()) {
                const std::wstring dir = PlayerDir(steam);
                bool has = false;
                if (sp.kind == Kind::Points) has = FileExists(dir + L"\\points_ledger.ndjson") || FileExists(dir + L"\\point_totals.json");
                else has = FileExists(dir + L"\\" + sp.fileName);
                if (has) ++n;
            }
            c.file = n;
        }
        if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring) && ps.useMysql()) {
            std::string sql;
            if (sp.kind == Kind::Points)
                sql = "SELECT COUNT(*) AS c FROM (SELECT steam_id64 FROM players WHERE points <> 0 UNION "
                      "SELECT steam_id64 FROM player_points_ledger UNION SELECT steam_id64 FROM player_point_totals) u";
            else
                // Players with data, not rows: watchtime has a row per creator, sessions/chat a row per event.
                sql = std::string("SELECT COUNT(DISTINCT steam_id64) AS c FROM ") + sp.table;
            ETUM::mysql::ResultSet rs;
            if (ps.m_mysql.Query(sql, &rs)) {
                auto v = rs.firstRow("c");
                c.mysql = v ? (int64_t)std::strtoll(v->c_str(), nullptr, 10) : 0;
            }
        }
    }

    // ── overwrite-shaped blob datasets ──────────────────────────────────
    bool ReadBlobDb(const Spec& sp, std::unordered_map<std::string, std::string>& out)
    {
        ETUM::mysql::ResultSet rs;
        std::string sql;
        if (sp.blobKind == BlobKind::Playtime) sql = "SELECT steam_id64, playtime_total_sec, confirmed_playtime_sec FROM player_playtime";
        else if (sp.blobKind == BlobKind::DinoStorage) sql = "SELECT steam_id64, purchased_slots FROM player_dino_storage";
        else {
            // no payload_json column any more: list the players that have
            // data, then rebuild each one's JSON from its columns (PlayerStore::dbPeekBlob).
            sql = std::string("SELECT DISTINCT steam_id64 FROM ") + sp.table;
            if (!ps.m_mysql.Query(sql, &rs)) return false;
            for (const auto& row : rs.rows()) {
                if (row.empty() || !row[0].has_value()) continue;
                std::string text = ps.dbPeekBlob(sp.table, Steam(*row[0]));
                if (!text.empty()) out[*row[0]] = std::move(text);
            }
            return true;
        }
        if (!ps.m_mysql.Query(sql, &rs)) return false;
        for (const auto& row : rs.rows()) {
            if (row.empty() || !row[0].has_value()) continue;
            auto col = [&](size_t i) { return (i < row.size() && row[i].has_value()) ? *row[i] : std::string("0"); };
            std::string text;
            if (sp.blobKind == BlobKind::Playtime)
                text = "{\"playtimeTotalSec\":" + col(1) + ",\"confirmedPlaytimeSec\":" + col(2) + "}";
            else if (sp.blobKind == BlobKind::DinoStorage)
                text = "{\"purchasedSlots\":" + col(1) + "}";
            else
                text = (row.size() > 1 && row[1].has_value()) ? *row[1] : std::string();
            if (!text.empty()) out[*row[0]] = std::move(text);
        }
        return true;
    }

    bool WriteBlobDb(const Spec& sp, const std::wstring& steam, const std::string& text)
    {
        if (sp.blobKind == BlobKind::Payload) return ps.dbUpsertBlob(sp.table, steam, text);
        cj::FlatObject obj;
        if (!cj::ParseFlatObject(text, obj)) return false;
        if (sp.blobKind == BlobKind::Playtime)
            return ps.dbUpsertPlaytime(steam, (int64_t)cj::GetNumber(obj, "playtimeTotalSec", 0.0),
                                        (int64_t)cj::GetNumber(obj, "confirmedPlaytimeSec", 0.0));
        return ps.dbUpsertDinoStorage(steam, (int32_t)cj::GetNumber(obj, "purchasedSlots", 0.0));
    }

    void TransferBlob(const Spec& sp, Direction dir, Outcome& o)
    {
        std::unordered_map<std::string, std::string> fileM, dbM;
        for (const auto& steam : FileSteams()) {
            std::string text = ps.readFileUtf8(PlayerDir(steam) + L"\\" + sp.fileName);
            if (!text.empty()) fileM[Utf8(steam)] = std::move(text);
        }
        // A failed read must be fatal, not "empty" — otherwise every player would look new.
        if (!ReadBlobDb(sp, dbM)) { o.Fatal(std::string("Could not read the ") + sp.table + " table."); return; }

        const bool toDb = (dir == Direction::FileToMysql);
        const auto& src = toDb ? fileM : dbM;
        const auto& dst = toDb ? dbM : fileM;
        const char* dstName = toDb ? "MySQL" : "the files";

        for (const auto& [steam, text] : src) {
            auto it = dst.find(steam);
            if (it != dst.end()) {
                if (ETUM::transfer::JsonEquivalent(text, it->second)) o.Identical(steam);
                else o.Skip("player " + steam + ": " + sp.label + " differs between the two sides — " + dstName + " copy kept");
                continue;
            }
            if (!ETUM::transfer::JsonValid(text)) { o.Fail("player " + steam + ": the source " + sp.label + " is empty or not valid JSON"); continue; }
            bool ok;
            if (toDb) ok = WriteBlobDb(sp, Steam(steam), text);
            else {
                ps.ensurePlayerDir(Steam(steam));
                ok = PlayerStore::overwriteFile(PlayerDir(Steam(steam)) + L"\\" + sp.fileName, text);
            }
            if (ok) o.Moved(steam); else o.Fail("player " + steam + ": the " + (toDb ? "database" : "file") + " write failed");
        }
    }

    size_t DeleteBlob(const Spec& sp, Direction dir, const std::vector<std::string>& keys)
    {
        size_t removed = 0;
        for (const auto& k : keys) {
            if (dir == Direction::FileToMysql) { if (DeleteFileW((PlayerDir(Steam(k)) + L"\\" + sp.fileName).c_str())) ++removed; }
            else if (DbExec(std::string("DELETE FROM ") + sp.table + " WHERE steam_id64 = ?", k)) ++removed;
        }
        return removed;
    }

    // ── profiles ────────────────────────────────────────────────────────
    bool ReadProfileFile(const std::wstring& steam, Profile& p)
    {
        std::string text = ps.readFileUtf8(PlayerDir(steam) + L"\\player_data.json");
        if (text.empty()) return false;
        auto f = ParseFlatFields(text);
        p.name = FieldOf(f, "displayName");
        p.isAdmin = FieldOf(f, "isAdminCred") == "true";
        p.lastSeen = FieldOf(f, "lastSeen");
        p.mumble = FieldOf(f, "mumbleHash");
        p.machine = FieldOf(f, "machineHash");
        p.hashSrc = FieldOf(f, "hashSource");
        p.ip = FieldOf(f, "lastKnownIp");
        return true;
    }

    bool ReadProfilesDb(std::unordered_map<std::string, Profile>& out)
    {
        ETUM::mysql::ResultSet rs;
        if (!ps.m_mysql.Query("SELECT steam_id64, display_name, is_admin_cred, last_seen, mumble_hash, machine_hash, "
                              "hash_source, last_known_ip FROM players", &rs)) return false;
        for (const auto& row : rs.rows()) {
            if (row.empty() || !row[0].has_value()) continue;
            auto col = [&](size_t i) { return (i < row.size() && row[i].has_value()) ? *row[i] : std::string(); };
            Profile p;
            p.name = col(1); p.isAdmin = col(2) == "1"; p.lastSeen = MySqlToIso(col(3));
            p.mumble = col(4); p.machine = col(5); p.hashSrc = col(6); p.ip = col(7);
            out[*row[0]] = std::move(p);
        }
        return true;
    }

    bool WriteProfile(bool toDb, const std::wstring& steam, const Profile& p)
    {
        const std::string json = ProfileJson(p);
        if (toDb) return ps.dbUpsertPlayers(steam, json);
        ps.ensurePlayerDir(steam);
        ps.mergeIntoPlayerData(PlayerDir(steam), json);
        return true;
    }

    // Returns the comma-separated names of conflicting credential fields (empty = no conflict) and sets
    // `changed`/`out` to what the destination would become.
    //
    // `isRequester`: this is the admin whose companion-app session started the transfer. Connecting is what
    // made the transfer possible, and connecting writes THIS player's credential hashes / IP into MySQL — so
    // their record always exists on both sides with credentials that differ for a harmless reason, and
    // skipping it as a "conflict" would make their own data impossible to transfer. For that one record the
    // destination's credentials (fresh, from the live authenticated connection when the destination is MySQL)
    // are kept as they are and don't count as a disagreement; everything else (name, last seen, IP when newer,
    // empty credential fields) still merges normally. The admin flag only ever moves false -> true here: the
    // requester passed the admin check to run this transfer, so a true flag is never wrong for them.
    static std::string MergeProfile(const Profile& dst, const Profile& src, Profile& out, bool& changed, bool isRequester)
    {
        out = dst;
        changed = false;
        std::string conflict;
        auto cred = [&](std::string& d, const std::string& s, const char* nm) {
            if (s.empty() || s == d) return;
            if (d.empty()) { d = s; changed = true; return; }
            if (isRequester) return; // keep the destination's credential, not a conflict
            if (!conflict.empty()) conflict += ", ";
            conflict += nm;
        };
        cred(out.mumble, src.mumble, "mumble hash");
        cred(out.machine, src.machine, "machine hash");
        cred(out.hashSrc, src.hashSrc, "hash source");
        if (src.isAdmin != dst.isAdmin) {
            if (isRequester) { if (src.isAdmin && !out.isAdmin) { out.isAdmin = true; changed = true; } }
            else { if (!conflict.empty()) conflict += ", "; conflict += "admin flag"; }
        }

        const bool srcNewer = !src.lastSeen.empty() && (dst.lastSeen.empty() || src.lastSeen > dst.lastSeen);
        if (srcNewer) {
            if (!src.name.empty() && src.name != out.name) { out.name = src.name; changed = true; }
            if (!src.ip.empty() && src.ip != out.ip) { out.ip = src.ip; changed = true; }
            out.lastSeen = src.lastSeen; changed = true;
        } else {
            if (out.name.empty() && !src.name.empty()) { out.name = src.name; changed = true; }
            if (out.ip.empty() && !src.ip.empty()) { out.ip = src.ip; changed = true; }
        }
        return conflict;
    }

    void TransferProfiles(Direction dir, Outcome& o)
    {
        std::unordered_map<std::string, Profile> fileM, dbM;
        for (const auto& steam : FileSteams()) {
            Profile p;
            if (ReadProfileFile(steam, p)) fileM[Utf8(steam)] = std::move(p);
        }
        if (!ReadProfilesDb(dbM)) { o.Fatal("Could not read the players table."); return; }

        const bool toDb = (dir == Direction::FileToMysql);
        const auto& src = toDb ? fileM : dbM;
        const auto& dst = toDb ? dbM : fileM;

        for (const auto& [steam, sp_] : src) {
            auto it = dst.find(steam);
            if (it == dst.end()) {
                if (WriteProfile(toDb, Steam(steam), sp_)) o.Moved(steam);
                else o.Fail("player " + steam + ": the " + (toDb ? "database" : "file") + " write failed");
                continue;
            }
            Profile merged; bool changed = false;
            const std::string& requester = ETUM::transfer::TransferRequester();
            const bool isRequester = !requester.empty() && steam == requester;
            const std::string conflict = MergeProfile(it->second, sp_, merged, changed, isRequester);
            if (!conflict.empty()) { o.Skip("player " + steam + ": " + conflict + " disagree between the two sides — left alone"); continue; }
            if (!changed) { o.Identical(steam); continue; }
            if (WriteProfile(toDb, Steam(steam), merged)) o.Merged(steam);
            else o.Fail("player " + steam + ": the " + (toDb ? "database" : "file") + " write failed");
        }
        // MySQL -> files: never offer deleting the source (the players row is referenced by every other table).
        if (!toDb) o.transferredKeys.clear();
    }

    // Rewrites player_data.json keeping only/dropping the named keys. keepOnly=true keeps ONLY `points`;
    // false drops `points` and keeps the rest. Removes the file if nothing is left.
    void RewritePlayerData(const std::wstring& steam, bool keepOnlyPoints)
    {
        const std::wstring path = PlayerDir(steam) + L"\\player_data.json";
        std::string text = ps.readFileUtf8(path);
        if (text.empty()) return;
        auto f = ParseFlatFields(text);
        std::string out = "{\n";
        size_t kept = 0;
        for (const auto& kv : f) {
            const bool isPoints = kv.first == "points";
            if (keepOnlyPoints != isPoints) continue;
            // strings were unescaped by ParseFlatFields; points/isAdminCred are literals
            const bool literal = kv.first == "points" || kv.first == "isAdminCred";
            if (kept++) out += ",\n";
            out += "  \"" + kv.first + "\": " + (literal ? kv.second : "\"" + cj::JsonEscape(kv.second) + "\"");
        }
        if (kept == 0) { DeleteFileW(path.c_str()); return; }
        out += "\n}\n";
        PlayerStore::overwriteFile(path, out);
    }

    size_t DeleteProfiles(Direction dir, const std::vector<std::string>& keys)
    {
        if (dir != Direction::FileToMysql) return 0;
        size_t n = 0;
        for (const auto& k : keys) { RewritePlayerData(Steam(k), /*keepOnlyPoints*/ true); ++n; }
        return n;
    }

    // ── points ──────────────────────────────────────────────────────────
    void ReadPointsFile(const std::wstring& steam, PointsData& d)
    {
        const std::wstring dir = PlayerDir(steam);
        d.balance = ps.PeekNumericField(steam, L"player_data.json", "\"points\"");
        std::vector<std::string> lines;
        if (ReadLines(dir + L"\\points_ledger.ndjson", lines)) {
            for (const auto& ln : lines) {
                cj::FlatObject o;
                if (!cj::ParseFlatObject(ln, o)) continue;
                LedgerEv e;
                e.ts = cj::GetString(o, "ts");
                if (e.ts.empty()) continue;
                e.source = cj::GetString(o, "source");
                e.delta = (int64_t)cj::GetNumber(o, "delta", 0.0);
                e.balance = (int64_t)cj::GetNumber(o, "balance", 0.0);
                e.reason = cj::GetString(o, "reason");
                d.events.push_back(std::move(e));
            }
        }
        cj::FlatObject t;
        std::string tj = ps.readFileUtf8(dir + L"\\point_totals.json");
        if (!tj.empty() && cj::ParseFlatObject(tj, t))
            for (const auto& kv : t) d.totals[kv.first] = (int64_t)cj::GetNumber(t, kv.first.c_str(), 0.0);
    }

    bool ReadPointsDb(const std::wstring& steam, PointsData& d)
    {
        const std::string s = Utf8(steam);
        d.balance = ps.dbPeekNumeric("players", steam, "points");
        ETUM::mysql::ResultSet rs;
        if (!ps.m_mysql.Query("SELECT event_ts, source, delta, balance, reason FROM player_points_ledger WHERE steam_id64 = '" +
                              ps.m_mysql.Escape(s) + "' ORDER BY event_ts ASC, id ASC", &rs)) return false;
        for (const auto& row : rs.rows()) {
            auto col = [&](size_t i) { return (i < row.size() && row[i].has_value()) ? *row[i] : std::string(); };
            LedgerEv e;
            e.ts = MySqlToIso(col(0));
            if (e.ts.empty()) continue;
            e.source = col(1);
            e.delta = _strtoi64(col(2).c_str(), nullptr, 10);
            e.balance = _strtoi64(col(3).c_str(), nullptr, 10);
            e.reason = col(4);
            d.events.push_back(std::move(e));
        }
        cj::FlatObject t;
        std::string tj = ps.dbPeekBlob("player_point_totals", steam);
        if (!tj.empty() && cj::ParseFlatObject(tj, t))
            for (const auto& kv : t) d.totals[kv.first] = (int64_t)cj::GetNumber(t, kv.first.c_str(), 0.0);
        return true;
    }

    // Applies `toAdd` events plus the matching balance/totals change at the destination. `copyAll` = the
    // destination had nothing, so balance and totals are copied from the source instead of derived.
    // Returns false on failure (partial progress is reflected in balance/totals so a re-run stays exact).
    bool WritePoints(bool toDb, const std::wstring& steam, const PointsData& src, const PointsData& dst,
                     const std::vector<LedgerEv>& toAdd, bool copyAll)
    {
        int64_t newBalance = copyAll ? src.balance : dst.balance;
        std::map<std::string, int64_t> newTotals = copyAll ? src.totals : dst.totals;
        bool ok = true;

        if (toDb) {
            if (!ps.dbEnsurePlayerRow(steam)) return false;
            for (const auto& e : toAdd) {
                if (!ps.dbInsertPointsLedger(steam, e.ts, e.source, e.delta, e.balance, e.reason)) { ok = false; break; }
                if (!copyAll) { newBalance += e.delta; newTotals[e.source] += e.delta; }
            }
            if (!ok && copyAll) {
                // The destination had NO points data, so removing what was just inserted restores it exactly.
                // (Leaving a partial ledger behind would make a re-run derive the balance from only the remainder.)
                DbExec("DELETE FROM player_points_ledger WHERE steam_id64 = ?", Utf8(steam));
                return false;
            }
            if (!ps.dbUpsertPlayers(steam, "{\"points\":" + std::to_string(newBalance) + "}")) ok = false;
            if (!newTotals.empty() && !ps.dbUpsertBlob("player_point_totals", steam, TotalsJson(newTotals))) ok = false;
            return ok;
        }

        ps.ensurePlayerDir(steam);
        const std::wstring dir = PlayerDir(steam);
        if (!toAdd.empty()) {
            std::vector<std::string> lines;
            ReadLines(dir + L"\\points_ledger.ndjson", lines);
            for (const auto& e : toAdd) {
                lines.push_back(LedgerLine(e));
                if (!copyAll) { newBalance += e.delta; newTotals[e.source] += e.delta; }
            }
            auto tsOf = [](const std::string& ln) { cj::FlatObject o; return cj::ParseFlatObject(ln, o) ? cj::GetString(o, "ts") : std::string(); };
            std::stable_sort(lines.begin(), lines.end(), [&](const std::string& a, const std::string& b) { return tsOf(a) < tsOf(b); });
            std::string blob;
            for (const auto& ln : lines) blob += ln + "\n";
            if (!PlayerStore::overwriteFile(dir + L"\\points_ledger.ndjson", blob)) return false;
        }
        ps.mergeIntoPlayerData(dir, "{\"points\":" + std::to_string(newBalance) + "}");
        if (!newTotals.empty() && !PlayerStore::overwriteFile(dir + L"\\point_totals.json", TotalsJson(newTotals))) ok = false;
        return ok;
    }

    void TransferPoints(Direction dir, Outcome& o)
    {
        const bool toDb = (dir == Direction::FileToMysql);

        std::vector<std::wstring> dbSteams;
        if (!QuerySteams("SELECT steam_id64 FROM players WHERE points <> 0 UNION SELECT steam_id64 FROM player_points_ledger "
                         "UNION SELECT steam_id64 FROM player_point_totals", dbSteams)) {
            o.Fatal("Could not read the points tables."); return;
        }
        std::vector<std::wstring> srcSteams = toDb ? FileSteams() : dbSteams;

        for (const auto& steam : srcSteams) {
            const std::string key = Utf8(steam);
            PointsData S, D;
            if (toDb) { ReadPointsFile(steam, S); if (!ReadPointsDb(steam, D)) { o.Fail("player " + key + ": could not read MySQL points data"); continue; } }
            else      { if (!ReadPointsDb(steam, S)) { o.Fail("player " + key + ": could not read MySQL points data"); continue; } ReadPointsFile(steam, D); }
            if (!S.Has()) continue;

            // Multiset diff: which source events does the destination not already have?
            std::unordered_map<std::string, int> dstCount;
            for (const auto& e : D.events) ++dstCount[LedgerKey(e)];
            std::vector<LedgerEv> toAdd;
            for (const auto& e : S.events) {
                auto it = dstCount.find(LedgerKey(e));
                if (it != dstCount.end() && it->second > 0) --it->second; else toAdd.push_back(e);
            }

            if (!D.Has()) {
                if (WritePoints(toDb, steam, S, D, S.events, /*copyAll*/ true)) o.Moved(key);
                else o.Fail("player " + key + ": the " + (toDb ? "database" : "file") + " write failed");
            } else if (toAdd.empty()) {
                if (S.events.empty() && S.balance != 0 && S.balance != D.balance)
                    o.Skip("player " + key + ": " + std::to_string(S.balance) + " points with no ledger history can't be combined with the "
                           "destination's " + std::to_string(D.balance));
                else o.Identical(key);
            } else {
                if (WritePoints(toDb, steam, S, D, toAdd, /*copyAll*/ false)) o.Merged(key);
                else o.Fail("player " + key + ": the " + (toDb ? "database" : "file") + " write failed (a re-run adds whatever is missing)");
            }
        }
    }

    size_t DeletePoints(Direction dir, const std::vector<std::string>& keys)
    {
        size_t n = 0;
        for (const auto& k : keys) {
            if (dir == Direction::FileToMysql) {
                const std::wstring d = PlayerDir(Steam(k));
                DeleteFileW((d + L"\\points_ledger.ndjson").c_str());
                DeleteFileW((d + L"\\point_totals.json").c_str());
                RewritePlayerData(Steam(k), /*keepOnlyPoints*/ false); // drops "points", keeps profile fields
                ++n;
            } else {
                bool a = DbExec("DELETE FROM player_points_ledger WHERE steam_id64 = ?", k);
                bool b = DbExec("DELETE FROM player_point_totals WHERE steam_id64 = ?", k);
                bool c = DbExec("UPDATE players SET points = 0 WHERE steam_id64 = ?", k);
                if (a && b && c) ++n;
            }
        }
        return n;
    }

    // ── sessions / chat logs ────────────────────────────────────────────
    bool ReadLogFile(const Spec& sp, const std::wstring& steam, std::vector<LogEv>& out, std::string& badNote)
    {
        std::vector<std::string> lines;
        if (!ReadLines(PlayerDir(steam) + L"\\" + sp.fileName, lines)) return true; // no file == no events
        size_t bad = 0;
        for (const auto& ln : lines) {
            LogEv e;
            if (sp.kind == Kind::Chat) {
                if (!ParseChatLine(ln, e)) { ++bad; continue; }
            } else {
                cj::FlatObject o;
                if (!cj::ParseFlatObject(ln, o)) { ++bad; continue; }
                const std::string type = cj::GetString(o, "event"), ts = cj::GetString(o, "ts");
                if (type.empty() || ts.size() < 19) { ++bad; continue; }
                e.ts = ts; e.line = ln; e.key = type + "|" + ts;
            }
            out.push_back(std::move(e));
        }
        if (bad) { badNote = std::to_string(bad) + " unreadable line(s) in the file"; return false; }
        NumberDuplicates(out);
        return true;
    }

    bool ReadLogDb(const Spec& sp, const std::wstring& steam, std::vector<LogEv>& out)
    {
        const std::string s = ps.m_mysql.Escape(Utf8(steam));
        ETUM::mysql::ResultSet rs;
        if (sp.kind == Kind::Chat) {
            if (!ps.m_mysql.Query("SELECT event_ts, sender_name, chat_mode, is_admin, message_text FROM player_chat_log "
                                  "WHERE steam_id64 = '" + s + "' ORDER BY event_ts ASC, id ASC", &rs)) return false;
            for (const auto& row : rs.rows()) {
                auto col = [&](size_t i) { return (i < row.size() && row[i].has_value()) ? *row[i] : std::string(); };
                LogEv e;
                e.ts = MySqlToIso(col(0));
                if (e.ts.empty()) continue;
                e.name = col(1); e.mode = col(2); e.isAdmin = col(3) == "1"; e.text = col(4);
                e.line = ChatLine(e.ts, e.mode, e.isAdmin, e.name, e.text);
                e.key = e.line;
                out.push_back(std::move(e));
            }
        } else {
            if (!ps.m_mysql.Query("SELECT event_type, event_ts, display_name, is_admin, safe_logged, cert_hash, "
                                  "linked_without_ip, ip, success FROM player_sessions WHERE steam_id64 = '" + s +
                                  "' ORDER BY event_ts ASC, id ASC", &rs)) return false;
            for (const auto& row : rs.rows()) {
                auto col = [&](size_t i) { return (i < row.size() && row[i].has_value()) ? *row[i] : std::string(); };
                auto has = [&](size_t i) { return i < row.size() && row[i].has_value(); };
                LogEv e;
                e.ts = MySqlToIso(col(1));
                if (e.ts.empty()) continue;
                e.key = col(0) + "|" + e.ts;
                // rebuild the event's JSON line from its columns, in the
                // same field order PlayerStore writes it to sessions.ndjson.
                std::string line = "{\"event\":\"" + cj::JsonEscape(col(0)) + "\",\"ts\":\"" + e.ts +
                                   "\",\"steamId64\":\"" + cj::JsonEscape(Utf8(steam)) + "\"";
                auto addStr  = [&](size_t i, const char* key) { if (has(i)) line += std::string(",\"") + key + "\":\"" + cj::JsonEscape(col(i)) + "\""; };
                auto addBool = [&](size_t i, const char* key) { if (has(i)) line += std::string(",\"") + key + "\":" + (col(i) == "1" ? "true" : "false"); };
                addStr(2, "displayName"); addBool(3, "isAdmin"); addBool(4, "safeLogged");
                addStr(5, "certHash"); addBool(6, "linkedWithoutIp"); addStr(7, "ip"); addBool(8, "success");
                line += "}";
                e.line = std::move(line);
                out.push_back(std::move(e));
            }
        }
        NumberDuplicates(out);
        return true;
    }

    // Appends `toAdd` to the destination log. DB: row inserts. File: read-merge-sort-rewrite.
    bool WriteLog(const Spec& sp, bool toDb, const std::wstring& steam, const std::vector<LogEv>& toAdd)
    {
        if (toDb) {
            for (const auto& e : toAdd) {
                bool ok = (sp.kind == Kind::Chat)
                    ? ps.dbInsertChatLog(steam, e.ts, e.name, e.mode, e.isAdmin, e.text)
                    : ps.dbInsertSession(steam, e.line);
                if (!ok) return false;
            }
            return true;
        }
        ps.ensurePlayerDir(steam);
        const std::wstring path = PlayerDir(steam) + L"\\" + sp.fileName;
        std::vector<std::string> lines;
        ReadLines(path, lines);
        for (const auto& e : toAdd) lines.push_back(e.line);
        auto tsOf = [&](const std::string& ln) -> std::string {
            if (sp.kind == Kind::Chat) { LogEv t; return ParseChatLine(ln, t) ? t.ts : std::string(); }
            cj::FlatObject o; return cj::ParseFlatObject(ln, o) ? cj::GetString(o, "ts") : std::string();
        };
        std::stable_sort(lines.begin(), lines.end(), [&](const std::string& a, const std::string& b) { return tsOf(a) < tsOf(b); });
        std::string blob;
        for (const auto& ln : lines) blob += ln + "\n";
        return PlayerStore::overwriteFile(path, blob);
    }

    void TransferLog(const Spec& sp, Direction dir, Outcome& o)
    {
        const bool toDb = (dir == Direction::FileToMysql);
        std::vector<std::wstring> dbSteams;
        if (!QuerySteams(std::string("SELECT DISTINCT steam_id64 FROM ") + sp.table, dbSteams)) {
            o.Fatal(std::string("Could not read the ") + sp.table + " table."); return;
        }
        const std::vector<std::wstring> srcSteams = toDb ? FileSteams() : dbSteams;

        for (const auto& steam : srcSteams) {
            const std::string key = Utf8(steam);
            std::vector<LogEv> S, D;
            std::string bad;
            bool okS, okD = true;
            if (toDb) { okS = ReadLogFile(sp, steam, S, bad); if (okS) okD = ReadLogDb(sp, steam, D); }
            else      { okS = ReadLogDb(sp, steam, S); if (okS) okD = ReadLogFile(sp, steam, D, bad); }
            if (!okS || !okD) {
                if (!bad.empty()) o.Skip("player " + key + ": " + bad + " — left alone so nothing is lost");
                else o.Fail("player " + key + ": could not read the " + sp.label);
                continue;
            }
            if (S.empty()) continue;

            std::unordered_set<std::string> have;
            for (const auto& e : D) have.insert(e.key);
            std::vector<LogEv> toAdd;
            for (const auto& e : S) if (!have.count(e.key)) toAdd.push_back(e);

            if (toAdd.empty()) { o.Identical(key); continue; }
            if (!WriteLog(sp, toDb, steam, toAdd)) { o.Fail("player " + key + ": the " + (toDb ? "database" : "file") + " write failed (a re-run adds whatever is missing)"); continue; }
            if (D.empty()) o.Moved(key); else o.Merged(key);
        }
    }

    size_t DeleteLog(const Spec& sp, Direction dir, const std::vector<std::string>& keys)
    {
        size_t n = 0;
        for (const auto& k : keys) {
            if (dir == Direction::FileToMysql) { if (DeleteFileW((PlayerDir(Steam(k)) + L"\\" + sp.fileName).c_str())) ++n; }
            else if (DbExec(std::string("DELETE FROM ") + sp.table + " WHERE steam_id64 = ?", k)) ++n;
        }
        return n;
    }
};

// ============================================================================
// PlayerStore public entry points
// ============================================================================

std::vector<PlayerStore::TransferDatasetInfo> PlayerStore::TransferDatasets()
{
    std::vector<TransferDatasetInfo> out;
    for (const auto& sp : PlayerStoreTransfer::Specs()) out.push_back({ sp.id, sp.label, sp.description });
    return out;
}

void PlayerStore::TransferCount(const std::string& datasetId, Counts& out)
{
    const auto* sp = PlayerStoreTransfer::Find(datasetId);
    if (!sp) return;
    PlayerStoreTransfer(*this).Count(*sp, out);
}

void PlayerStore::Transfer(const std::string& datasetId, Direction dir, Outcome& out)
{
    const auto* sp = PlayerStoreTransfer::Find(datasetId);
    if (!sp) { out.Fatal("Unknown data group."); return; }
    PlayerStoreTransfer t(*this);
    if (!t.Ready(out)) return;
    switch (sp->kind) {
    case PlayerStoreTransfer::Kind::Points:   t.TransferPoints(dir, out); break;
    case PlayerStoreTransfer::Kind::Profiles: t.TransferProfiles(dir, out); break;
    case PlayerStoreTransfer::Kind::Blob:     t.TransferBlob(*sp, dir, out); break;
    case PlayerStoreTransfer::Kind::Sessions:
    case PlayerStoreTransfer::Kind::Chat:     t.TransferLog(*sp, dir, out); break;
    }
}

size_t PlayerStore::TransferDeleteSource(const std::string& datasetId, Direction dir, const std::vector<std::string>& keys)
{
    const auto* sp = PlayerStoreTransfer::Find(datasetId);
    if (!sp) return 0;
    PlayerStoreTransfer t(*this);
    if (!useMysql()) return 0;
    switch (sp->kind) {
    case PlayerStoreTransfer::Kind::Points:   return t.DeletePoints(dir, keys);
    case PlayerStoreTransfer::Kind::Profiles: return t.DeleteProfiles(dir, keys);
    case PlayerStoreTransfer::Kind::Blob:     return t.DeleteBlob(*sp, dir, keys);
    case PlayerStoreTransfer::Kind::Sessions:
    case PlayerStoreTransfer::Kind::Chat:     return t.DeleteLog(*sp, dir, keys);
    }
    return 0;
}

} // namespace ETUM
