#pragma once
// ============================================================
// mod_mysql_wide.h
//
// Helpers for tables whose per-entity row grows columns on demand: one row per player /
// preset, where a key that used to live in a JSON blob is a real column that is ADDed the
// first time it appears (see schema.sql's header comment). Header-only on purpose - no
// project-file change, and mod_skin_animation.cpp / mod_dino_skins.cpp share it.
//
// mod_player_store.cpp has its own copy of the row-upsert variant of this (UpsertWideRow)
// that predates this header; this one is the UPDATE-an-existing-row variant used for the
// animation columns on the three skin-preset tables, where the row already exists.
// ============================================================
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mod_logger.h"
#include "mod_mysql_client.h"

namespace ETUM::mysql::wide {

struct Cell { std::string name, type, sql; };   // column name, SQL type if it must be created, SQL literal ("NULL" ok)

inline std::string ToLowerAscii(std::string s)
{
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return s;
}

// MySQL identifiers: <= 64 characters, no control characters, no trailing space, nothing outside the BMP.
inline bool ValidColumnName(const std::string& n)
{
    if (n.empty() || n.back() == ' ') return false;
    size_t chars = 0;
    for (unsigned char ch : n) {
        if (ch < 0x20 || ch == 0x7F) return false;
        if (ch >= 0xF0) return false;
        if ((ch & 0xC0) != 0x80) ++chars;
    }
    return chars <= 64;
}

inline std::string QuoteIdent(const std::string& n)
{
    std::string out = "`";
    for (char ch : n) { if (ch == '`') out += "``"; else out += ch; }
    return out + "`";
}

// lowercase column name -> real name, for every column the table currently has.
inline bool LoadColumns(Connection& c, const std::string& table, std::map<std::string, std::string>& out)
{
    ResultSet rs;
    if (!c.Query("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = '" +
                 c.Escape(table) + "'", &rs)) return false;
    for (const auto& row : rs.rows())
        if (!row.empty() && row[0].has_value()) out[ToLowerAscii(*row[0])] = *row[0];
    return true;
}

// Sets the given cells on the row where keyCol = keySql, adding any column that doesn't exist yet,
// and sets every OTHER existing column whose name starts with managedPrefix (e.g. "anim_") to NULL -
// the cells are the whole truth for that prefix, so an animation removed from a preset must not
// linger in the table. The row must already exist (this is an UPDATE).
inline bool UpdateManagedColumns(Connection& c, const std::string& table, const std::string& keyCol,
                                 const std::string& keySql, std::vector<Cell> cells, const std::string& managedPrefix)
{
    std::map<std::string, std::string> cols;
    if (!LoadColumns(c, table, cols)) return false;

    std::vector<Cell> use;
    std::set<std::string> seen;
    std::string alter;
    for (auto& cell : cells) {
        if (!ValidColumnName(cell.name)) {
            LOG_WARN("MySQL: %hs: '%hs' can't be a column name - skipped", table.c_str(), cell.name.c_str());
            continue;
        }
        const std::string lower = ToLowerAscii(cell.name);
        if (!seen.insert(lower).second) continue;
        auto it = cols.find(lower);
        if (it != cols.end()) cell.name = it->second;
        else {
            if (!alter.empty()) alter += ", ";
            alter += "ADD COLUMN " + QuoteIdent(cell.name) + " " + cell.type + " NULL";
            cols[lower] = cell.name;
        }
        use.push_back(std::move(cell));
    }
    if (!alter.empty() && !c.Query("ALTER TABLE " + table + " " + alter)) return false;

    const std::string pfx = ToLowerAscii(managedPrefix);
    for (const auto& [lower, real] : cols)
        if (!seen.count(lower) && lower.compare(0, pfx.size(), pfx) == 0) use.push_back({ real, "", "NULL" });

    if (use.empty()) return true;
    std::string sql = "UPDATE " + table + " SET ";
    for (size_t i = 0; i < use.size(); ++i) {
        if (i) sql += ", ";
        sql += QuoteIdent(use[i].name) + " = " + use[i].sql;
    }
    sql += " WHERE " + QuoteIdent(keyCol) + " = " + keySql;
    return c.Query(sql);
}

} // namespace ETUM::mysql::wide
