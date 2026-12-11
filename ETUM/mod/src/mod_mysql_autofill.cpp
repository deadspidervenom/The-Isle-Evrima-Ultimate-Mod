// ============================================================
// PURPOSE: mod_mysql_autofill.h implementation. See that file's own AI
//          notes for the full design rationale.
// ============================================================
#include "mod_mysql_autofill.h"
#include "mod_mysql_client.h"
#include "mod_features.h"
#include "mod_config.h"
#include "mod_logger.h"
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace ETUM { extern InjConfig g_cfg; } // [standing convention] no header-level extern

namespace ETUM::mysql {

namespace {

// Strips "--" line comments and splits on ';', trimming whitespace and
// dropping empty statements. See mod_mysql_autofill.h for why
// this simple pass is safe for schema.sql specifically, rather than a
// general-purpose SQL statement parser.
std::vector<std::string> SplitSchemaStatements(const std::string& text)
{
    std::string stripped;
    stripped.reserve(text.size());
    {
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            size_t commentPos = line.find("--");
            if (commentPos != std::string::npos) line = line.substr(0, commentPos);
            stripped += line;
            stripped += '\n';
        }
    }

    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i < stripped.size(); ++i) {
        if (stripped[i] != ';') continue;
        std::string stmt = stripped.substr(start, i - start);
        size_t a = stmt.find_first_not_of(" \t\r\n");
        if (a != std::string::npos) {
            size_t b = stmt.find_last_not_of(" \t\r\n");
            out.push_back(stmt.substr(a, b - a + 1));
        }
        start = i + 1;
    }
    return out;
}

// True if `stmt` is "CREATE TABLE IF NOT EXISTS <table>" followed by whitespace or '('
// (so "player_dino_snapshots" does not also match "player_dino_snapshot_fields").
bool IsCreateTableFor(const std::string& stmt, const char* table)
{
    static const std::string prefix = "CREATE TABLE IF NOT EXISTS ";
    if (stmt.compare(0, prefix.size(), prefix) != 0) return false;
    const size_t n = std::strlen(table);
    if (stmt.compare(prefix.size(), n, table) != 0) return false;
    const size_t e = prefix.size() + n;
    return e >= stmt.size() || stmt[e] == ' ' || stmt[e] == '(' || stmt[e] == '\n' || stmt[e] == '\r' || stmt[e] == '\t';
}

} // anonymous namespace

bool AutoFillSchemaIfNeeded(const std::wstring& schemaPath)
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        LOG_DIAG("[MySQL AutoFill] mysql_mirroring is off — nothing to do.");
        return true;
    }

    ETUM::mysql::Connection conn;
    ETUM::mysql::MySqlConfig cfg;
    cfg.host     = ETUM::g_cfg.mysqlHost;
    cfg.port     = ETUM::g_cfg.mysqlPort;
    cfg.user     = ETUM::g_cfg.mysqlUser;
    cfg.password = ETUM::g_cfg.mysqlPassword;
    cfg.database = ETUM::g_cfg.mysqlDatabase;
    if (!conn.Connect(cfg)) {
        LOG_WARN("[MySQL AutoFill] Could not connect to %hs@%hs:%d/%hs to check/apply the schema — "
            "every registry will keep retrying its own connection separately, but none of them "
            "auto-create tables themselves. Create the database and run deploy/mysql/schema.sql "
            "by hand, or fix the connection and restart.",
            cfg.user.c_str(), cfg.host.c_str(), cfg.port, cfg.database.c_str());
        return false;
    }

    // "players" specifically because everything else FKs to it (see
    // schema.sql) — if it exists, the schema was very likely already
    // applied; if it doesn't, nothing has been set up yet. Never
    // re-applies over an existing database either way.
    ETUM::mysql::ResultSet rs;
    if (conn.Query("SHOW TABLES LIKE 'players'", &rs) && !rs.empty()) {
        LOG_DIAG("[MySQL AutoFill] 'players' table already exists — schema already applied, nothing to do.");
        return true;
    }

    LOG_BASIC("[MySQL AutoFill] Empty database detected — applying schema.sql automatically.");

    std::ifstream f(schemaPath, std::ios::binary);
    if (!f.is_open()) {
        LOG_WARN("[MySQL AutoFill] schema.sql not found at %ls — create the database tables by hand "
            "using deploy/mysql/schema.sql, or place the file there and restart.", schemaPath.c_str());
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string fullText = ss.str();

    auto statements = SplitSchemaStatements(fullText);
    // Dino snapshot captures live in ONE of two tables, picked by config.ini's
    // snapshot_storage_mode: "wide" -> player_dino_snapshot_fields, "blob" ->
    // player_dino_snapshots. Only the one in use is created here; the other would just
    // sit empty. (Running schema.sql by hand still creates both.)
    const bool wideSnapshots = (ETUM::g_cfg.snapshotStorageMode == "wide");

    size_t ok = 0, failed = 0, skipped = 0;
    for (const auto& stmt : statements) {
        if (stmt.empty()) continue;
        if ((wideSnapshots  && IsCreateTableFor(stmt, "player_dino_snapshots")) ||
            (!wideSnapshots && IsCreateTableFor(stmt, "player_dino_snapshot_fields")))
        {
            ++skipped;
            LOG_DIAG("[MySQL AutoFill] Not creating the %hs snapshot table (snapshot_storage_mode = %hs).",
                wideSnapshots ? "blob" : "wide", wideSnapshots ? "wide" : "blob");
            continue;
        }
        if (conn.Query(stmt)) {
            ++ok;
        } else {
            ++failed;
            // First 80 chars is enough to identify which CREATE TABLE this
            // was without flooding the log with a full multi-line statement.
            LOG_WARN("[MySQL AutoFill] Statement failed (continuing with the rest): %hs",
                stmt.substr(0, 80).c_str());
        }
    }

    LOG_BASIC("[MySQL AutoFill] Applied schema.sql: %zu statement(s) succeeded, %zu failed, %zu skipped (unused snapshot table).", ok, failed, skipped);
    return failed == 0;
}

} // namespace ETUM::mysql
