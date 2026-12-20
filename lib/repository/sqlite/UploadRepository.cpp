#include "netdisk-cpp/repository/sqlite/UploadRepository.hpp"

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
        void blob(SQLite::Statement& statement, int index, const std::string& value)
        {
            statement.bind(index, value.data(), static_cast<int>(value.size()));
        }
        const std::string select_record =
            "SELECT s.id,request_id,directory,name,expected,prefix,identity,stamp,original,state,"
            "owner,created,expires,size,offset,generation,confirmed,COALESCE(r.digest,''),"
            "COALESCE(r.committed,0) FROM upload_sessions s LEFT JOIN upload_receipts r ON "
            "s.id=r.id ";

        auto read(SQLite::Statement& query) -> UploadRecord
        {
            UploadRecord r;
            int i{};
            for (auto* field : {&r.id_, &r.request_, &r.directory_, &r.name_, &r.expected_,
                                &r.prefix_, &r.identity_, &r.stamp_, &r.original_, &r.state_})
                *field = query.getColumn(i++).getString();
            r.owner_ = query.getColumn(10).getInt64();
            r.created_ = query.getColumn(11).getInt64();
            r.expires_ = query.getColumn(12).getInt64();
            r.size_ = query.getColumn(13).getInt64();
            r.offset_ = query.getColumn(14).getInt64();
            r.generation_ = query.getColumn(15).getInt64();
            r.confirmed_ = query.getColumn(16).getInt() != 0;
            r.digest_ = query.getColumn(17).getString();
            r.committed_ = query.getColumn(18).getInt64();
            return r;
        }
    } // namespace

    UploadRepository::UploadRepository(const std::filesystem::path& path, const std::string& users)
        : db_(utf8(path), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE)
    {
        db_.exec("PRAGMA locking_mode=EXCLUSIVE");
        db_.exec("PRAGMA foreign_keys=ON");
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
        // Obtain and retain SQLite's exclusive lock before either listener becomes ready.
        db_.exec("UPDATE upload_meta SET version=1");
        tx.commit();
    }

    auto UploadRepository::find(std::int64_t owner, const std::string& id, bool request)
        -> std::optional<UploadRecord>
    {
        SQLite::Statement q(db_, select_record + (request ? "WHERE owner=? AND request_id=?"
                                                          : "WHERE owner=? AND s.id=?"));
        q.bind(1, owner);
        blob(q, 2, id);
        if (q.executeStep())
            return read(q);
        return {};
    }

    auto UploadRepository::page(std::int64_t owner, const std::string& state,
                                const std::string& after, unsigned limit) -> UploadPage
    {
        SQLite::Statement q(db_, select_record +
                                     "WHERE owner=?1 AND (?2='' OR state=?2 OR (?2='ACTIVE' AND "
                                     "state IN ('OPEN','READY'))) AND "
                                     "(length(?3)=0 OR (created,s.id)<(SELECT created,id FROM "
                                     "upload_sessions WHERE owner=?1 AND id=?3)) "
                                     "ORDER BY created DESC,s.id DESC LIMIT ?4");
        q.bind(1, owner);
        q.bind(2, state);
        blob(q, 3, after);
        q.bind(4, static_cast<int>(limit + 1));
        UploadPage result;
        while (q.executeStep())
        {
            if (result.items_.size() == limit)
            {
                result.next_ = result.items_.back().id_;
                break;
            }
            result.items_.push_back(read(q));
        }
        return result;
    }

    auto UploadRepository::pending(bool recovery, std::int64_t now) -> std::vector<UploadRecord>
    {
        SQLite::Statement q(
            db_, select_record + "WHERE state NOT IN ('COMMITTED','ABORTED','EXPIRED','IN_DOUBT') "
                                 "AND (? OR expires<=?)");
        q.bind(1, static_cast<int>(recovery));
        q.bind(2, now);
        std::vector<UploadRecord> result;
        while (q.executeStep())
            result.push_back(read(q));
        return result;
    }

    auto UploadRepository::fits(std::int64_t owner, std::uint64_t bytes) -> bool
    {
        constexpr std::uint64_t gib = 1ULL << 30;
        SQLite::Statement q(
            db_, "SELECT count(*),coalesce(sum(size),0),coalesce(sum(owner=?1),0),"
                 "coalesce(sum(CASE WHEN owner=?1 THEN size ELSE 0 END),0) "
                 "FROM upload_sessions WHERE state NOT IN ('COMMITTED','ABORTED','EXPIRED')");
        q.bind(1, owner);
        q.executeStep();
        return bytes <= 64 * gib && q.getColumn(0).getInt() < 64 && q.getColumn(2).getInt() < 8 &&
               static_cast<std::uint64_t>(q.getColumn(1).getInt64()) <= 256 * gib - bytes &&
               static_cast<std::uint64_t>(q.getColumn(3).getInt64()) <= 64 * gib - bytes;
    }

    void UploadRepository::insert(const UploadRecord& r)
    {
        SQLite::Statement q(
            db_, "INSERT INTO upload_sessions VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        blob(q, 1, r.id_);
        blob(q, 2, r.request_);
        q.bind(3, r.directory_);
        q.bind(4, r.name_);
        blob(q, 5, r.expected_);
        blob(q, 6, r.prefix_);
        q.bind(7, r.identity_);
        q.bind(8, r.stamp_);
        q.bind(9, r.original_);
        q.bind(10, r.state_);
        q.bind(11, r.owner_);
        q.bind(12, r.created_);
        q.bind(13, r.expires_);
        q.bind(14, static_cast<std::int64_t>(r.size_));
        q.bind(15, static_cast<std::int64_t>(r.offset_));
        q.bind(16, static_cast<std::int64_t>(r.generation_));
        q.bind(17, static_cast<int>(r.confirmed_));
        q.exec();
    }

    void UploadRepository::save(const UploadRecord& r)
    {
        SQLite::Transaction tx(db_);
        SQLite::Statement q(
            db_, "UPDATE upload_sessions SET state=?,offset=?,generation=?,prefix=?,"
                 "identity=?,stamp=?,expires=? WHERE id=? AND owner=? AND generation<=?");
        q.bind(1, r.state_);
        q.bind(2, static_cast<std::int64_t>(r.offset_));
        q.bind(3, static_cast<std::int64_t>(r.generation_));
        blob(q, 4, r.prefix_);
        q.bind(5, r.identity_);
        q.bind(6, r.stamp_);
        q.bind(7, r.expires_);
        blob(q, 8, r.id_);
        q.bind(9, r.owner_);
        q.bind(10, static_cast<std::int64_t>(r.generation_));
        if (q.exec() != 1)
            throw std::runtime_error("Stale upload generation");
        if (r.state_ == "COMMITTED")
        {
            SQLite::Statement receipt(db_, "INSERT INTO upload_receipts VALUES(?,?,?)");
            blob(receipt, 1, r.id_);
            blob(receipt, 2, r.digest_);
            receipt.bind(3, r.committed_);
            receipt.exec();
        }
        tx.commit();
    }

    void UploadRepository::purge(std::int64_t now)
    {
        SQLite::Statement q(db_, "DELETE FROM upload_sessions WHERE expires<=? AND state IN "
                                 "('COMMITTED','EXPIRED','ABORTED')");
        q.bind(1, now);
        q.exec();
    }
} // namespace netdisk::repository::sqlite
