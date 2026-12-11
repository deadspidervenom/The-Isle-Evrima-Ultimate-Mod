// ============================================================
// PURPOSE: Implementation of the Connector/C wrapper declared in
//          mod_mysql_client.h. See that header's notes for
//          the licensing/linking/threading decisions this file assumes.
//
// Notes:
//   The #include <mysql.h> below resolves once the SDK wiring
//   described in IsleETUMmod.vcxproj's wiring-note block is done
//   NOT yet done as of this
//   file's creation. This .cpp will not compile until then.
//   API surface used here was confirmed directly against a clone
//   of mariadb-corporation/mariadb-connector-c (not guessed from
//   memory/training data): mysql_stmt_* function signatures live
//   in include/mariadb_stmt.h (pulled in via mysql.h), MYSQL_BIND
//   is struct st_mysql_bind in the same header. All the plain
//   (non "_start"/"_cont" async) entry points used below are
//   real, synchronous, exported functions.
// ============================================================

#include "mod_mysql_client.h"
#include "mod_logger.h"

#include <cstring>
#include <mysql.h>

namespace ETUM::mysql {

// ---- ResultSet --------------------------------------------------------

std::optional<std::string> ResultSet::firstRow(const std::string& column) const
{
    if (rows_.empty()) return std::nullopt;
    for (size_t i = 0; i < columns_.size(); ++i)
    {
        if (columns_[i] == column) return rows_[0][i];
    }
    return std::nullopt;
}

// ---- Connection ---------------------------------------------------------

Connection::~Connection()
{
    Close();
}

bool Connection::Connect(const MySqlConfig& cfg)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cfg_ = cfg;

    if (handle_) { mysql_close(reinterpret_cast<MYSQL*>(handle_)); handle_ = nullptr; ++generation_; }

    MYSQL* h = mysql_init(nullptr);
    if (!h)
    {
        LOG_WARN("[MySqlClient] mysql_init failed (out of memory).");
        return false;
    }

    // Reasonable bounded timeouts — a stalled MySQL host must never hang
    // PlayerStore's single write thread indefinitely (matches the "soft
    // failure, not fatal to the mod" rule this project uses everywhere
    // else network-adjacent — see mod_ice_client.h step 4).
    unsigned int timeoutSec = 5;
    mysql_options(h, MYSQL_OPT_CONNECT_TIMEOUT, &timeoutSec);
    mysql_options(h, MYSQL_OPT_READ_TIMEOUT, &timeoutSec);
    mysql_options(h, MYSQL_OPT_WRITE_TIMEOUT, &timeoutSec);

    MYSQL* result = mysql_real_connect(h,
        cfg.host.c_str(),
        cfg.user.c_str(),
        cfg.password.c_str(),
        cfg.database.c_str(),
        static_cast<unsigned int>(cfg.port),
        nullptr, 0);

    if (!result)
    {
        LOG_WARN("[MySqlClient] connect to %hs:%d/%hs failed: %hs",
            cfg.host.c_str(), cfg.port, cfg.database.c_str(), mysql_error(h));
        mysql_close(h);
        handle_ = nullptr;
        return false;
    }

    // utf8mb4 end to end, matching schema.sql's table charset.
    mysql_set_character_set(h, "utf8mb4");

    handle_ = reinterpret_cast<st_mysql*>(h);
    LOG_DIAG("[MySqlClient] connected to %hs:%d/%hs.",
        cfg.host.c_str(), cfg.port, cfg.database.c_str());
    return true;
}

bool Connection::IsConnected() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return handle_ != nullptr;
}

void Connection::Close()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_)
    {
        mysql_close(reinterpret_cast<MYSQL*>(handle_));
        handle_ = nullptr;
        ++generation_;
    }
}

bool Connection::EnsurePing()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!handle_) return false;

    if (mysql_ping(reinterpret_cast<MYSQL*>(handle_)) == 0) return true;

    // mysql_ping failed — the connection dropped. One reconnect attempt
    // using the config we connected with originally, matching this
    // project's existing single-retry-then-log pattern (e.g.
    // mod_ice_client.cpp's reconnect loop) rather than looping here.
    LOG_WARN("[MySqlClient] ping failed (%hs) — attempting one reconnect.",
        mysql_error(reinterpret_cast<MYSQL*>(handle_)));

    mysql_close(reinterpret_cast<MYSQL*>(handle_));
    handle_ = nullptr;
    ++generation_; // every statement prepared on the old connection is now dead — see PreparedStatement::Execute

    MYSQL* h = mysql_init(nullptr);
    if (!h) return false;

    unsigned int timeoutSec = 5;
    mysql_options(h, MYSQL_OPT_CONNECT_TIMEOUT, &timeoutSec);
    mysql_options(h, MYSQL_OPT_READ_TIMEOUT, &timeoutSec);
    mysql_options(h, MYSQL_OPT_WRITE_TIMEOUT, &timeoutSec);

    MYSQL* result = mysql_real_connect(h,
        cfg_.host.c_str(), cfg_.user.c_str(), cfg_.password.c_str(),
        cfg_.database.c_str(), static_cast<unsigned int>(cfg_.port), nullptr, 0);

    if (!result)
    {
        LOG_WARN("[MySqlClient] reconnect failed: %hs", mysql_error(h));
        mysql_close(h);
        return false;
    }

    mysql_set_character_set(h, "utf8mb4");
    handle_ = reinterpret_cast<st_mysql*>(h);
    LOG_DIAG("[MySqlClient] reconnected.");
    return true;
}

std::string Connection::Escape(const std::string& in) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!handle_) return {};

    std::string out;
    out.resize(in.size() * 2 + 1);
    unsigned long len = mysql_real_escape_string(
        reinterpret_cast<MYSQL*>(handle_), out.data(), in.c_str(),
        static_cast<unsigned long>(in.size()));
    out.resize(len);
    return out;
}

bool Connection::Query(const std::string& sql, ResultSet* outResult)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!handle_)
    {
        LOG_WARN("[MySqlClient] Query() called with no connection: %hs", sql.c_str());
        return false;
    }

    MYSQL* h = reinterpret_cast<MYSQL*>(handle_);
    if (mysql_real_query(h, sql.c_str(), static_cast<unsigned long>(sql.size())) != 0)
    {
        LOG_WARN("[MySqlClient] query failed: %hs -- SQL: %hs", mysql_error(h), sql.c_str());
        return false;
    }

    MYSQL_RES* res = mysql_store_result(h);
    if (!res)
    {
        // No result set is expected/fine for INSERT/UPDATE/DELETE/DDL —
        // only a genuine error path if the query was expected to return
        // rows, which the caller finds out by checking outResult->empty().
        if (mysql_field_count(h) != 0)
        {
            LOG_WARN("[MySqlClient] mysql_store_result failed: %hs -- SQL: %hs",
                mysql_error(h), sql.c_str());
            return false;
        }
        return true;
    }

    if (outResult)
    {
        outResult->columns_.clear();
        outResult->rows_.clear();

        unsigned int numFields = mysql_num_fields(res);
        MYSQL_FIELD* fields = mysql_fetch_fields(res);
        outResult->columns_.reserve(numFields);
        for (unsigned int i = 0; i < numFields; ++i)
            outResult->columns_.emplace_back(fields[i].name);

        MYSQL_ROW row;
        while ((row = mysql_fetch_row(res)) != nullptr)
        {
            unsigned long* lengths = mysql_fetch_lengths(res);
            Row r;
            r.reserve(numFields);
            for (unsigned int i = 0; i < numFields; ++i)
            {
                if (row[i] == nullptr) r.emplace_back(std::nullopt);
                else r.emplace_back(std::string(row[i], lengths[i]));
            }
            outResult->rows_.emplace_back(std::move(r));
        }
    }

    mysql_free_result(res);
    return true;
}

std::string Connection::LastError() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!handle_) return "not connected";
    return mysql_error(reinterpret_cast<MYSQL*>(handle_));
}

// ---- PreparedStatement --------------------------------------------------

namespace {
    constexpr int kBindString = 0;
    constexpr int kBindInt64  = 1;
    constexpr int kBindDouble = 2;
    constexpr int kBindBool   = 3;
    constexpr int kBindNull   = 4;
}

PreparedStatement::PreparedStatement(Connection& conn) : conn_(conn) {}

PreparedStatement::~PreparedStatement()
{
    // Same mutex as every other use of the connection: mysql_stmt_close talks
    // to the server on the shared socket, so it must not interleave with another
    // thread's query/execute/ping. (After a reconnect libmariadb has already
    // detached this statement from the dead connection; closing it just frees it.)
    std::lock_guard<std::mutex> lock(conn_.mutex_);
    if (stmt_) mysql_stmt_close(reinterpret_cast<MYSQL_STMT*>(stmt_));
}

bool PreparedStatement::Prepare(const std::string& sql)
{
    std::lock_guard<std::mutex> lock(conn_.mutex_);
    if (!conn_.handle_)
    {
        LOG_WARN("[MySqlClient] Prepare() called with no connection: %hs", sql.c_str());
        return false;
    }

    MYSQL_STMT* stmt = mysql_stmt_init(reinterpret_cast<MYSQL*>(conn_.handle_));
    if (!stmt)
    {
        LOG_WARN("[MySqlClient] mysql_stmt_init failed: %hs",
            mysql_error(reinterpret_cast<MYSQL*>(conn_.handle_)));
        return false;
    }

    if (mysql_stmt_prepare(stmt, sql.c_str(), static_cast<unsigned long>(sql.size())) != 0)
    {
        LOG_WARN("[MySqlClient] mysql_stmt_prepare failed: %hs -- SQL: %hs",
            mysql_stmt_error(stmt), sql.c_str());
        mysql_stmt_close(stmt);
        return false;
    }

    stmt_ = reinterpret_cast<st_mysql_stmt*>(stmt);
    prepGeneration_ = conn_.generation_;
    return true;
}

void PreparedStatement::BindString(const std::string& value)
{
    size_t idx = stringStorage_.size();
    stringStorage_.push_back(value);
    pending_.push_back({ kBindString, idx });
}

void PreparedStatement::BindInt64(int64_t value)
{
    size_t idx = int64Storage_.size();
    int64Storage_.push_back(value);
    pending_.push_back({ kBindInt64, idx });
}

void PreparedStatement::BindDouble(double value)
{
    size_t idx = doubleStorage_.size();
    doubleStorage_.push_back(value);
    pending_.push_back({ kBindDouble, idx });
}

void PreparedStatement::BindBool(bool value)
{
    size_t idx = boolStorage_.size();
    boolStorage_.push_back(value ? 1 : 0);
    pending_.push_back({ kBindBool, idx });
}

void PreparedStatement::BindNull()
{
    pending_.push_back({ kBindNull, 0 });
}

bool PreparedStatement::Execute()
{
    // Hold the connection mutex for the WHOLE bind+execute. Prepare() and Query()
    // always did; Execute() did not, so the heartbeat thread's live-dino upsert,
    // the store-and-load path and EnsurePing could all drive the same MYSQL* at
    // once — corrupting the TLS stream ("message or signature altered"), failing
    // the ping, and EnsurePing's mysql_close() then freed the connection out from
    // under a statement still mid-execute (access violation reading 0x320).
    std::lock_guard<std::mutex> lock(conn_.mutex_);

    if (!stmt_)
    {
        LOG_WARN("[MySqlClient] Execute() called before a successful Prepare().");
        return false;
    }
    if (!conn_.handle_ || prepGeneration_ != conn_.generation_)
    {
        LOG_WARN("[MySqlClient] Execute() refused: the connection was closed/reconnected since this statement was prepared.");
        return false;
    }

    MYSQL_STMT* stmt = reinterpret_cast<MYSQL_STMT*>(stmt_);

    // One nullFlag per bound param, all zero (not-null) except the
    // kBindNull entries — must be a stable buffer, same lifetime
    // requirement as everything else MYSQL_BIND points at.
    nullFlagStorage_.assign(pending_.size(), 0);

    std::vector<MYSQL_BIND> binds(pending_.size());
    for (size_t i = 0; i < pending_.size(); ++i)
    {
        MYSQL_BIND& b = binds[i];
        std::memset(&b, 0, sizeof(b));
        const PendingBind& p = pending_[i];

        switch (p.kind)
        {
        case kBindString:
        {
            std::string& s = stringStorage_[p.storageIndex];
            lengthStorage_.push_back(static_cast<unsigned long>(s.size()));
            b.buffer_type   = MYSQL_TYPE_STRING;
            b.buffer        = s.data();
            b.buffer_length = static_cast<unsigned long>(s.size());
            b.length        = &lengthStorage_.back();
            break;
        }
        case kBindInt64:
            b.buffer_type = MYSQL_TYPE_LONGLONG;
            b.buffer      = &int64Storage_[p.storageIndex];
            break;
        case kBindDouble:
            b.buffer_type = MYSQL_TYPE_DOUBLE;
            b.buffer      = &doubleStorage_[p.storageIndex];
            break;
        case kBindBool:
            b.buffer_type = MYSQL_TYPE_TINY;
            b.buffer      = &boolStorage_[p.storageIndex];
            break;
        case kBindNull:
            b.buffer_type      = MYSQL_TYPE_NULL;
            b.is_null           = &nullFlagStorage_[i];
            nullFlagStorage_[i] = 1;
            break;
        }
        b.is_null = b.is_null ? b.is_null : &nullFlagStorage_[i];
    }

    if (!binds.empty() && mysql_stmt_bind_param(stmt, binds.data()) != 0)
    {
        LOG_WARN("[MySqlClient] mysql_stmt_bind_param failed: %hs", mysql_stmt_error(stmt));
        return false;
    }

    if (mysql_stmt_execute(stmt) != 0)
    {
        LOG_WARN("[MySqlClient] mysql_stmt_execute failed: %hs", mysql_stmt_error(stmt));
        return false;
    }

    return true;
}

unsigned long long PreparedStatement::AffectedRows() const
{
    std::lock_guard<std::mutex> lock(conn_.mutex_);
    if (!stmt_ || prepGeneration_ != conn_.generation_) return 0;
    return mysql_stmt_affected_rows(reinterpret_cast<MYSQL_STMT*>(stmt_));
}

unsigned long long PreparedStatement::InsertId() const
{
    std::lock_guard<std::mutex> lock(conn_.mutex_);
    if (!stmt_ || prepGeneration_ != conn_.generation_) return 0;
    return mysql_stmt_insert_id(reinterpret_cast<MYSQL_STMT*>(stmt_));
}

std::string PreparedStatement::LastError() const
{
    std::lock_guard<std::mutex> lock(conn_.mutex_);
    if (!stmt_) return "not prepared";
    if (prepGeneration_ != conn_.generation_) return "connection was reconnected since this statement was prepared";
    return mysql_stmt_error(reinterpret_cast<MYSQL_STMT*>(stmt_));
}

} // namespace ETUM::mysql
