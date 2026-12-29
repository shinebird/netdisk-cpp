#include "netdisk-cpp/repository/sqlite/DownloadRepository.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <thread>

#include <boost/scope/scope_exit.hpp>

#include <sqlite3.h>

namespace netdisk::repository::sqlite
{
    namespace
    {
        template <typename Fn> void retryBusy(Fn&& fn)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            auto delay = std::chrono::milliseconds(5);
            for (;;)
            {
                try
                {
                    fn();
                    return;
                }
                catch (const SQLite::Exception& ex)
                {
                    const int code = ex.getErrorCode();
                    if ((code != SQLITE_BUSY && code != SQLITE_LOCKED) ||
                        std::chrono::steady_clock::now() >= deadline)
                        throw;
                    std::this_thread::sleep_for(delay);
                    delay = std::min(delay * 2, std::chrono::milliseconds(25));
                }
            }
        }

        auto database(const std::filesystem::path& directory, OpenMode mode) -> std::string
        {
            if (directory.empty())
                throw std::invalid_argument("Missing download state directory");
            if (mode == OpenMode::create)
                std::filesystem::create_directories(directory);
            auto name = (directory / "downloads.db").u8string();
            return {name.begin(), name.end()};
        }

        const std::string columns =
            "task_id,server,username,protocol,remote_path,local_path,stage_identity,file_version,"
            "prefix_sha256,expected_sha256,final_sha256,state,file_size,confirmed_bytes,grpc_port,"
            "overwrite";
        auto read(SQLite::Statement& q) -> DownloadRecord
        {
            DownloadRecord r;
            int i{};
            for (auto* field :
                 {&r.task_, &r.server_, &r.username_, &r.protocol_, &r.remote_, &r.target_,
                  &r.identity_, &r.version_, &r.prefix_, &r.expected_, &r.digest_, &r.state_})
                *field = q.getColumn(i++).getString();
            const auto size = q.getColumn(12).getInt64();
            const auto confirmed = q.getColumn(13).getInt64();
            const auto port = q.getColumn(14).getInt64();
            if (size < 0 || confirmed < 0 || confirmed > size || port < 0 || port > 65535 ||
                r.prefix_.size() != 32 || r.version_.empty() || r.identity_.empty() ||
                (!r.expected_.empty() && r.expected_.size() != 32) ||
                (!r.digest_.empty() && r.digest_.size() != 32))
                throw std::runtime_error("Invalid download record");
            r.size_ = size;
            r.confirmed_ = confirmed;
            r.grpc_port_ = static_cast<std::uint16_t>(port);
            r.overwrite_ = q.getColumn(15).getInt() == 1;
            return r;
        }
        void blob(SQLite::Statement& q, int index, const std::string& bytes)
        {
            q.bind(index, bytes.data(), static_cast<int>(bytes.size()));
        }
        void saveOptions(SQLite::Database& db, const DownloadRecord& r)
        {
            if (r.limit_)
            {
                SQLite::Statement rate(
                    db, "INSERT INTO download_limits VALUES(?,?) ON CONFLICT(task_id) DO UPDATE "
                        "SET rate=excluded.rate WHERE rate<>excluded.rate");
                rate.bind(1, r.task_);
                rate.bind(2, static_cast<std::int64_t>(r.limit_));
                rate.exec();
            }
            else
            {
                SQLite::Statement clear(db, "DELETE FROM download_limits WHERE task_id=?");
                clear.bind(1, r.task_);
                clear.exec();
            }
            const auto& d = r.delta_;
            if (!d.enabled_)
                return;
            SQLite::Statement q(db, "INSERT OR REPLACE INTO download_delta VALUES(?,?,?,?,?,?,?)");
            q.bind(1, r.task_);
            q.bind(2, static_cast<int>(d.fallback_));
            q.bind(3, static_cast<std::int64_t>(d.reused_));
            q.bind(4, static_cast<std::int64_t>(d.literal_));
            q.bind(5, static_cast<std::int64_t>(d.signatures_));
            blob(q, 6, d.digest_);
            q.bind(7, d.basis_);
            q.exec();
        }
        auto loadDelta(SQLite::Database& db, DownloadRecord r, bool supported) -> DownloadRecord
        {
            if (db.tableExists("download_limits"))
            {
                SQLite::Statement rate(db, "SELECT rate FROM download_limits WHERE task_id=?");
                rate.bind(1, r.task_);
                if (rate.executeStep())
                {
                    r.limit_ = rate.getColumn(0).getInt64();
                    if (r.limit_ > 9007199254740991ULL)
                        throw std::runtime_error("Invalid download rate");
                }
            }
            if (!supported)
                return r;
            SQLite::Statement q(db, "SELECT fallback,reused,literal,signatures,source_digest,basis "
                                    "FROM download_delta WHERE task_id=?");
            q.bind(1, r.task_);
            if (q.executeStep())
            {
                auto& d = r.delta_;
                d.enabled_ = true;
                d.fallback_ = q.getColumn(0).getInt() != 0;
                d.reused_ = q.getColumn(1).getInt64();
                d.literal_ = q.getColumn(2).getInt64();
                d.signatures_ = q.getColumn(3).getInt64();
                d.digest_ = q.getColumn(4).getString();
                d.basis_ = q.getColumn(5).getString();
                if (d.reused_ > r.confirmed_ || d.literal_ != r.confirmed_ - d.reused_ ||
                    (!d.fallback_ && (d.digest_.size() != 32 || d.basis_.empty())))
                    throw std::runtime_error("Invalid download delta progress");
            }
            return r;
        }
    } // namespace

    auto DownloadRepository::exists(const std::filesystem::path& directory) -> bool
    {
        return std::filesystem::exists(directory / "downloads.db");
    }

    DownloadRepository::DownloadRepository(const std::filesystem::path& directory, OpenMode mode)
        : db_(database(directory, mode), mode == OpenMode::existing
                                             ? SQLite::OPEN_READONLY
                                             : SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE)
    {
        db_.exec("PRAGMA busy_timeout=5000");
        if (mode == OpenMode::existing)
        {
            delta_ = db_.tableExists("download_delta");
            return;
        }
        db_.exec("PRAGMA foreign_keys=ON");
        retryBusy(
            [&]
            {
                if (db_.execAndGet("PRAGMA journal_mode").getString() != "wal")
                    db_.exec("PRAGMA journal_mode=WAL");
            });
        db_.exec("PRAGMA synchronous=FULL");
        retryBusy(
            [&]
            {
                const bool has_task = db_.tableExists("download_task");
                bool needs_protocol_migration = false;
                if (has_task)
                {
                    SQLite::Statement schema_q(
                        db_, "SELECT sql FROM sqlite_master WHERE type='table' AND "
                             "name='download_task'");
                    if (schema_q.executeStep())
                    {
                        const std::string ddl = schema_q.getColumn(0).getString();
                        needs_protocol_migration = ddl.find("'http3'") == std::string::npos ||
                                                   ddl.find("'http3-auto'") == std::string::npos;
                    }
                }
                if (has_task && !needs_protocol_migration && db_.tableExists("download_delta") &&
                    db_.tableExists("download_limits"))
                    return;
                const boost::scope::scope_exit restore_fk(
                    [&]
                    {
                        if (needs_protocol_migration)
                            db_.exec("PRAGMA foreign_keys=ON");
                    });
                if (needs_protocol_migration)
                    db_.exec("PRAGMA foreign_keys=OFF");
                SQLite::Transaction tx(db_, SQLite::TransactionBehavior::IMMEDIATE);
                if (needs_protocol_migration)
                {
                    db_.exec("DROP TABLE IF EXISTS download_task_new");
                    db_.exec(
                        "CREATE TABLE download_task_new("
                        "task_id TEXT PRIMARY KEY, server TEXT NOT NULL, username TEXT NOT NULL,"
                        "protocol TEXT NOT NULL CHECK(protocol IN "
                        "('http','grpc','http3','http3-auto')),remote_path "
                        "TEXT NOT NULL,"
                        "local_path TEXT NOT NULL,stage_identity TEXT NOT NULL,file_version TEXT "
                        "NOT NULL,"
                        "prefix_sha256 BLOB NOT NULL,expected_sha256 BLOB NOT NULL,final_sha256 "
                        "BLOB NOT NULL,"
                        "state TEXT NOT NULL CHECK(state IN "
                        "('DOWNLOADING','PAUSED','STALE','FAILED','READY','PUBLISHING')),"
                        "file_size INTEGER NOT NULL CHECK(file_size>=0),"
                        "confirmed_bytes INTEGER NOT NULL CHECK(confirmed_bytes BETWEEN 0 AND "
                        "file_size),"
                        "grpc_port INTEGER NOT NULL CHECK(grpc_port BETWEEN 0 AND 65535),"
                        "overwrite INTEGER NOT NULL CHECK(overwrite IN (0,1)),"
                        "updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')))");
                    db_.exec("INSERT INTO download_task_new(" + columns + ",updated_at) SELECT " +
                             columns + ",updated_at FROM download_task");
                    db_.exec("DROP TABLE download_task");
                    db_.exec("ALTER TABLE download_task_new RENAME TO download_task");
                }
                else
                {
                    db_.exec(
                        "CREATE TABLE IF NOT EXISTS download_task("
                        "task_id TEXT PRIMARY KEY, server TEXT NOT NULL, username TEXT NOT NULL,"
                        "protocol TEXT NOT NULL CHECK(protocol IN "
                        "('http','grpc','http3','http3-auto')),remote_path "
                        "TEXT NOT NULL,"
                        "local_path TEXT NOT NULL,stage_identity TEXT NOT NULL,file_version TEXT "
                        "NOT NULL,"
                        "prefix_sha256 BLOB NOT NULL,expected_sha256 BLOB NOT NULL,final_sha256 "
                        "BLOB NOT NULL,"
                        "state TEXT NOT NULL CHECK(state IN "
                        "('DOWNLOADING','PAUSED','STALE','FAILED','READY','PUBLISHING')),"
                        "file_size INTEGER NOT NULL CHECK(file_size>=0),"
                        "confirmed_bytes INTEGER NOT NULL CHECK(confirmed_bytes BETWEEN 0 AND "
                        "file_size),"
                        "grpc_port INTEGER NOT NULL CHECK(grpc_port BETWEEN 0 AND 65535),"
                        "overwrite INTEGER NOT NULL CHECK(overwrite IN (0,1)),"
                        "updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')))");
                }
                db_.exec(
                    "CREATE TABLE IF NOT EXISTS download_delta(task_id TEXT PRIMARY KEY REFERENCES "
                    "download_task(task_id) ON DELETE CASCADE,"
                    "fallback INTEGER NOT NULL,reused INTEGER NOT NULL,literal INTEGER NOT "
                    "NULL,signatures "
                    "INTEGER NOT NULL,source_digest BLOB NOT NULL,basis TEXT NOT NULL)");
                db_.exec(
                    "CREATE TABLE IF NOT EXISTS download_limits(task_id TEXT PRIMARY KEY "
                    "REFERENCES "
                    "download_task(task_id) ON DELETE CASCADE,rate INTEGER NOT NULL CHECK(rate "
                    "BETWEEN 1 AND 9007199254740991))");
                tx.commit();
            });
        delta_ = true;
    }

    auto DownloadRepository::load(const std::string& task) -> DownloadRecord
    {
        SQLite::Statement q(db_, "SELECT " + columns + " FROM download_task WHERE task_id=?");
        q.bind(1, task);
        if (!q.executeStep())
            throw std::runtime_error("Unknown download task");
        return loadDelta(db_, read(q), delta_);
    }
    auto DownloadRepository::list() -> std::vector<DownloadRecord>
    {
        SQLite::Statement q(db_, "SELECT " + columns +
                                     " FROM download_task ORDER BY updated_at DESC,task_id");
        std::vector<DownloadRecord> rows;
        while (q.executeStep())
            rows.push_back(loadDelta(db_, read(q), delta_));
        return rows;
    }
    void DownloadRepository::insert(const DownloadRecord& r)
    {
        SQLite::Transaction tx(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement q(db_, "INSERT INTO download_task(" + columns +
                                     ") VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        int i = 1;
        for (const auto* v : {&r.task_, &r.server_, &r.username_, &r.protocol_, &r.remote_,
                              &r.target_, &r.identity_, &r.version_})
            q.bind(i++, *v);
        blob(q, 9, r.prefix_);
        blob(q, 10, r.expected_);
        blob(q, 11, r.digest_);
        q.bind(12, r.state_);
        q.bind(13, static_cast<std::int64_t>(r.size_));
        q.bind(14, static_cast<std::int64_t>(r.confirmed_));
        q.bind(15, static_cast<int>(r.grpc_port_));
        q.bind(16, static_cast<int>(r.overwrite_));
        q.exec();
        saveOptions(db_, r);
        tx.commit();
    }
    void DownloadRepository::save(const DownloadRecord& r)
    {
        SQLite::Transaction tx(db_, SQLite::TransactionBehavior::IMMEDIATE);
        SQLite::Statement q(
            db_,
            "UPDATE download_task SET confirmed_bytes=?,prefix_sha256=?,final_sha256=?,state=?,"
            "protocol=?,grpc_port=?,updated_at=strftime('%s','now') WHERE task_id=? AND "
            "stage_identity=?");
        q.bind(1, static_cast<std::int64_t>(r.confirmed_));
        blob(q, 2, r.prefix_);
        blob(q, 3, r.digest_);
        q.bind(4, r.state_);
        q.bind(5, r.protocol_);
        q.bind(6, static_cast<int>(r.grpc_port_));
        q.bind(7, r.task_);
        q.bind(8, r.identity_);
        if (q.exec() != 1)
            throw std::runtime_error("Download record changed");
        saveOptions(db_, r);
        tx.commit();
    }
    void DownloadRepository::erase(const std::string& task)
    {
        SQLite::Statement q(db_, "DELETE FROM download_task WHERE task_id=?");
        q.bind(1, task);
        if (q.exec() != 1)
            throw std::runtime_error("Unknown download task");
    }
} // namespace netdisk::repository::sqlite
