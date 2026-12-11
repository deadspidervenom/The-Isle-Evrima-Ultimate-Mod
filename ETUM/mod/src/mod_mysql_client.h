#pragma once
// ============================================================
// PURPOSE: Thin C++ wrapper around the MariaDB Connector/C API, used by
//          PlayerStore (mod_player_store.cpp) once feature_toggle.ini's
//          mysql_mirroring is true. Two call shapes are exposed, matching PlayerStore's two
//          real access patterns:
//            - Connection::Query()      — raw SQL text, for the read
//              ("Peek*") path, which is always keyed by an internally-
//              generated steamId64 (digits only, never raw user input).
//            - PreparedStatement        — parameterized INSERT/UPDATE/
//              DELETE, for every write, since several tables hold real
//              caller-controlled text (display names, chat messages,
//              admin "reason" strings) that must never be concatenated
//              into SQL directly.
//
// Notes:
//   LICENSING (checked against a clone of
//   mariadb-corporation/mariadb-connector-c): LGPL-2.1-or-later —
//   the "-or-later" clause is what makes this AGPL-3.0-compatible
//   (LGPL code can be used by/linked into an AGPL project; the
//   "or later" option additionally means LGPL-3.0 terms are
//   available if ever needed). This is a genuinely different
//   situation from the Ice SDK (GPL-2.0-ONLY, no later-version
//   clause, incompatible — see mod_ice_client.h and
//   — Connector/C is fine to actually link.
//   Build note: the Connector/C headers and import library are vendored
//   under ETUM/mod/vendor/mariadb-connector-c. The matching
//   libmariadb.dll is NOT in the repo and must sit next to
//   version.dll at runtime.
//   Dynamic linking, matching's decision:
//   link against libmariadb's import lib, ship libmariadb.dll
//   alongside version.dll in deploy/. This keeps LGPL-2.1's
//   "you must allow the LGPL component to be swapped out"
//   condition trivially satisfied (replace the DLL) without any
//   source-disclosure obligation on ETUM's own code, which pure
//   dynamic linking against an LGPL library doesn't trigger.
//   Connection is NOT safe for concurrent use of the SAME
//   Connection object from multiple threads at once (the
//   underlying MYSQL* handle isn't) — PlayerStore's single
//   write-thread pattern already
//   gives every WRITE a natural single caller. Reads (Peek*) can
//   come from other threads though, so Connection internally
//   guards every call with its own mutex rather than assuming
//   the caller serializes for it.
//   All bound values in a PreparedStatement must stay alive until
//   Execute() runs — MYSQL_BIND holds raw pointers, not copies.
//   BindString/BindInt64/etc. below copy the value into the
//   PreparedStatement's own internal storage (deques, so
//   pointers stay stable across further Bind* calls, unlike a
//   vector which can reallocate), so callers never need to keep
//   their own temporaries alive — bind directly from a temporary
//   expression and it's fine.
// ============================================================

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Forward-declared rather than #including <mysql.h> here, so nothing
// outside this .cpp needs the Connector/C headers on its include path.
struct st_mysql;
struct st_mysql_stmt;
struct st_mysql_bind;

namespace ETUM::mysql {

struct MySqlConfig {
    std::string host;
    int         port = 3306;
    std::string user;
    std::string password;
    std::string database;
};

// One field in a result row. Empty optional == SQL NULL, distinct from
// an empty string — callers must check has_value() before treating a
// column as "".
using Field = std::optional<std::string>;
using Row   = std::vector<Field>;

// Small, eagerly-materialized result set — every row is fetched and
// converted to strings immediately in Query(), then the underlying
// MYSQL_RES is freed. No lazy/streaming iteration. That's the right
// tradeoff here: every query PlayerStore issues is scoped to a single
// player (at most a handful of rows — e.g. player_watchtime's per-
// creator rows), never a table scan.
class ResultSet {
public:
    ResultSet() = default;

    size_t columnCount() const { return columns_.size(); }
    const std::vector<std::string>& columnNames() const { return columns_; }
    const std::vector<Row>& rows() const { return rows_; }
    bool empty() const { return rows_.empty(); }

    // Convenience for the extremely common "one row, look up by column
    // name" case (e.g. reading the players row for a single steamId64).
    // Returns nullopt if there's no row, no such column, or the value
    // is SQL NULL.
    std::optional<std::string> firstRow(const std::string& column) const;

private:
    friend class Connection;
    std::vector<std::string> columns_;
    std::vector<Row> rows_;
};

class Connection {
public:
    Connection() = default;
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Logs a clear reason and returns false on failure; never throws.
    // Matches this project's existing "soft failure, not fatal to the
    // mod" convention — a MySQL
    // outage should not crash the server, PlayerStore falls back to
    // file storage for that write (see mod_player_store.cpp).
    bool Connect(const MySqlConfig& cfg);
    bool IsConnected() const;
    void Close();

    // Cheap keepalive + one reconnect attempt if the ping fails. Call
    // before any operation issued from a long-lived thread (the
    // PlayerStore write thread, primarily) rather than assuming a
    // connection made at startup is still good hours later.
    bool EnsurePing();

    // Escapes text for safe interpolation into a raw Query() string.
    // Prefer PreparedStatement for anything with real caller-controlled
    // content — this exists for the read path's simple, internally-
    // generated WHERE clauses (steamId64, etc.), not as a general-
    // purpose substitute for parameter binding.
    std::string Escape(const std::string& in) const;

    // Raw SQL text. Returns false (and logs) on a query error; a
    // successful query with no result rows (e.g. an UPDATE) still
    // returns true with outResult left empty if provided.
    bool Query(const std::string& sql, ResultSet* outResult = nullptr);

    std::string LastError() const;

private:
    friend class PreparedStatement;
    st_mysql* handle_ = nullptr;
    MySqlConfig cfg_;
    mutable std::mutex mutex_;
    // Bumped (under mutex_) every time handle_ is closed or replaced
    // (Close, EnsurePing's reconnect). A PreparedStatement remembers the value
    // it was prepared under and refuses to run if it no longer matches: libmariadb
    // invalidates every statement of a connection on mysql_close(), and executing
    // one afterwards (or racing the close) was the earlier access violation.
    uint64_t generation_ = 0;
};

// Parameterized INSERT/UPDATE/DELETE. Bind* calls must be made in the
// same order as the '?' placeholders in the SQL passed to Prepare().
class PreparedStatement {
public:
    explicit PreparedStatement(Connection& conn);
    ~PreparedStatement();
    PreparedStatement(const PreparedStatement&) = delete;
    PreparedStatement& operator=(const PreparedStatement&) = delete;

    bool Prepare(const std::string& sql);

    void BindString(const std::string& value);
    void BindInt64(int64_t value);
    void BindDouble(double value);
    void BindBool(bool value);
    void BindNull();

    // Runs the statement. Returns false (and logs) on error.
    bool Execute();

    unsigned long long AffectedRows() const;
    unsigned long long InsertId() const; // valid after an INSERT into an AUTO_INCREMENT column
    std::string LastError() const;

private:
    Connection& conn_;
    st_mysql_stmt* stmt_ = nullptr;
    uint64_t prepGeneration_ = 0; // conn_.generation_ at Prepare(); mismatch == connection was closed/reconnected since

    // Stable backing storage for bound values — MYSQL_BIND points into
    // these, so they must outlive Execute(). deque, not vector: pushing
    // a new element never invalidates a pointer into an earlier one.
    std::deque<std::string> stringStorage_;
    std::deque<int64_t>     int64Storage_;
    std::deque<double>      doubleStorage_;
    std::deque<signed char> boolStorage_;   // MYSQL_TYPE_TINY buffer
    std::deque<unsigned long> lengthStorage_;
    std::deque<char>        nullFlagStorage_; // my_bool is `typedef char my_bool` in the vendored mysql.h — plain char, NOT signed char (distinct types in C++; MSVC C2440/C2446 otherwise)

    struct PendingBind {
        int kind; // see .cpp: 0=string 1=int64 2=double 3=bool 4=null
        size_t storageIndex;
    };
    std::vector<PendingBind> pending_;
};

} // namespace ETUM::mysql
