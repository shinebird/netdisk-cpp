#include "netdisk-cpp/repository/sqlite/UploadRepository.hpp"

#include <stdexcept>

namespace netdisk::repository::sqlite
{
    namespace
    {
        void blob(SQLite::Statement& statement, int index, const std::string& value)
        {
            statement.bind(index, value.data(), static_cast<int>(value.size()));
        }
        void saveDelta(SQLite::Database& db, const UploadRecord& r)
        {
            const auto& d = r.delta_;
            if (!d.enabled_)
                return;
            SQLite::Statement q(db, "INSERT OR REPLACE INTO upload_delta VALUES(?,?,?,?,?,?)");
            blob(q, 1, r.id_);
            q.bind(2, static_cast<int>(d.fallback_));
            q.bind(3, static_cast<std::int64_t>(d.reused_));
            q.bind(4, static_cast<std::int64_t>(d.literal_));
            q.bind(5, static_cast<std::int64_t>(d.signatures_));
            blob(q, 6, d.digest_);
            q.exec();
        }
        const std::string select_record =
            "SELECT s.id,request_id,directory,name,expected,prefix,identity,stamp,original,state,"
            "owner,created,expires,size,offset,generation,confirmed,COALESCE(r.digest,''),"
            "COALESCE(r.committed,0),d.fallback,d.reused,d.literal,d.signatures,d.source_digest "
            "FROM upload_sessions s LEFT JOIN upload_receipts r ON "
            "s.id=r.id LEFT JOIN upload_delta d ON s.id=d.upload_id ";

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
            if (!query.getColumn(19).isNull())
            {
                auto& d = r.delta_;
                d.enabled_ = true;
                d.fallback_ = query.getColumn(19).getInt() != 0;
                d.reused_ = query.getColumn(20).getInt64();
                d.literal_ = query.getColumn(21).getInt64();
                d.signatures_ = query.getColumn(22).getInt64();
                d.digest_ = query.getColumn(23).getString();
                if (d.reused_ > r.offset_ || d.literal_ != r.offset_ - d.reused_ ||
                    (r.offset_ && !d.fallback_ && d.digest_.size() != 32))
                    throw std::runtime_error("Invalid upload delta progress");
            }
            return r;
        }
    } // namespace

    auto UploadRepository::lookup(std::int64_t owner, const std::string& id, bool request)
        -> std::optional<UploadRecord>
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Statement q(db, select_record + (request ? "WHERE owner=? AND request_id=?"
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
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Statement q(db, select_record +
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
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Statement q(
            db, select_record + "WHERE state NOT IN ('COMMITTED','ABORTED','EXPIRED','IN_DOUBT') "
                                "AND (? OR expires<=?)");
        q.bind(1, static_cast<int>(recovery));
        q.bind(2, now);
        std::vector<UploadRecord> result;
        while (q.executeStep())
            result.push_back(read(q));
        return result;
    }

    auto UploadRepository::fits(std::int64_t owner, std::uint64_t bytes, const UploadLimits& limits)
        -> bool
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Statement q(
            db, "SELECT count(*),coalesce(sum(size),0),coalesce(sum(owner=?1),0),"
                "coalesce(sum(CASE WHEN owner=?1 THEN size ELSE 0 END),0) "
                "FROM upload_sessions WHERE state NOT IN ('COMMITTED','ABORTED','EXPIRED')");
        q.bind(1, owner);
        q.executeStep();
        return bytes <= limits.owner_bytes_ && bytes <= limits.total_bytes_ &&
               q.getColumn(0).getInt64() < limits.total_count_ &&
               q.getColumn(2).getInt64() < limits.owner_count_ &&
               static_cast<std::uint64_t>(q.getColumn(1).getInt64()) <=
                   limits.total_bytes_ - bytes &&
               static_cast<std::uint64_t>(q.getColumn(3).getInt64()) <= limits.owner_bytes_ - bytes;
    }

    void UploadRepository::insert(const UploadRecord& r)
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement q(
            db, "INSERT INTO upload_sessions VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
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
        saveDelta(db, r);
        tx.commit();
    }

    void UploadRepository::save(const UploadRecord& r)
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement q(
            db, "UPDATE upload_sessions SET state=?,offset=?,generation=?,prefix=?,"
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
        saveDelta(db, r);
        if (r.state_ == "COMMITTED")
        {
            SQLite::Statement receipt(db, "INSERT INTO upload_receipts VALUES(?,?,?)");
            blob(receipt, 1, r.id_);
            blob(receipt, 2, r.digest_);
            receipt.bind(3, r.committed_);
            receipt.exec();
        }
        tx.commit();
    }

    void UploadRepository::purge(std::int64_t now)
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Statement q(db, "DELETE FROM upload_sessions WHERE expires<=? AND state IN "
                                "('COMMITTED','EXPIRED','ABORTED')");
        q.bind(1, now);
        q.exec();
    }
} // namespace netdisk::repository::sqlite
