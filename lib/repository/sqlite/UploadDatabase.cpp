#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

#include <stdexcept>

namespace netdisk::repository::sqlite
{
    namespace
    {
        auto utf8(const std::filesystem::path& path) -> std::string
        {
            auto u = path.u8string();
            return {u.begin(), u.end()};
        }
    } // namespace

    UploadDatabase::UploadDatabase(const std::filesystem::path& path, const std::string& users)
        : db_(utf8(path), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE)
    {
        db_.exec("PRAGMA locking_mode=EXCLUSIVE");
        db_.exec("PRAGMA foreign_keys=ON");
        db_.exec("PRAGMA journal_mode=WAL");
        db_.exec("PRAGMA synchronous=FULL");
        SQLite::Transaction tx(db_);
        if (db_.execAndGet("SELECT count(*) FROM sqlite_master WHERE type='table'").getInt() == 0)
        {
            db_.exec("CREATE TABLE upload_meta(version INTEGER, users TEXT)");
            SQLite::Statement init(db_, "INSERT INTO upload_meta VALUES(1,?)");
            init.bind(1, users);
            init.exec();
            db_.exec(
                "CREATE TABLE upload_sessions(id BLOB PRIMARY KEY, request_id BLOB NOT NULL,"
                "directory TEXT NOT NULL,name TEXT NOT NULL,expected BLOB NOT NULL,prefix BLOB NOT "
                "NULL,"
                "identity TEXT NOT NULL,stamp TEXT NOT NULL,original TEXT NOT NULL,state TEXT NOT "
                "NULL,"
                "owner INTEGER NOT NULL,created INTEGER NOT NULL,expires INTEGER NOT NULL,"
                "size INTEGER NOT NULL,offset INTEGER NOT NULL CHECK(offset BETWEEN 0 AND size),"
                "generation INTEGER NOT NULL,confirmed INTEGER NOT NULL,UNIQUE(owner,request_id))");
            db_.exec("CREATE INDEX uploads_expires ON upload_sessions(expires)");
            db_.exec(
                "CREATE TABLE upload_receipts(id BLOB PRIMARY KEY REFERENCES upload_sessions(id)"
                " ON DELETE CASCADE, digest BLOB NOT NULL, committed INTEGER NOT NULL)");
        }
        SQLite::Statement check(db_, "SELECT version,users FROM upload_meta");
        if (!check.executeStep() || check.getColumn(0).getInt() != 1 ||
            check.getColumn(1).getString() != users)
            throw std::runtime_error("Incompatible uploads.db or user database");
        check.reset();
        db_.exec("CREATE TABLE IF NOT EXISTS upload_delta(upload_id BLOB PRIMARY KEY REFERENCES "
                 "upload_sessions(id) ON DELETE CASCADE,"
                 "fallback INTEGER NOT NULL,reused INTEGER NOT NULL,literal INTEGER NOT "
                 "NULL,signatures INTEGER NOT NULL,source_digest BLOB NOT NULL)");
        // Obtain and retain SQLite's exclusive lock before either listener becomes ready.
        db_.exec("UPDATE upload_meta SET version=1");
        tx.commit();
    }
} // namespace netdisk::repository::sqlite
