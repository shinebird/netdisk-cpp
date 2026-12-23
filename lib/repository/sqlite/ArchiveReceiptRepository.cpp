#include "netdisk-cpp/repository/sqlite/ArchiveReceiptRepository.hpp"
#include "ArchiveIncrementalStats.hpp"
#include "ArchiveLinkStats.hpp"

#include <stdexcept>
#include <utility>
#include <vector>

namespace netdisk::repository::sqlite
{
    namespace
    {
        void blob(SQLite::Statement& q, int index, const std::string& bytes)
        {
            q.bind(index, bytes.data(), static_cast<int>(bytes.size()));
        }

        void expire(SQLite::Database& db, std::int64_t now)
        {
            SQLite::Statement q(db, "DELETE FROM archive_receipts WHERE expires<=?");
            q.bind(1, now);
            q.exec();
        }

        void trim(SQLite::Database& db, std::int64_t owner)
        {
            SQLite::Statement q(db, "DELETE FROM archive_receipts WHERE rowid IN (SELECT rowid "
                                    "FROM archive_receipts WHERE owner=? AND finished IS NOT NULL "
                                    "ORDER BY finished DESC,rowid DESC LIMIT -1 OFFSET ?)");
            q.bind(1, owner);
            q.bind(2, archive_owner_limit);
            q.exec();
        }

        void trimAll(SQLite::Database& db)
        {
            SQLite::Statement q(
                db,
                "DELETE FROM archive_receipts WHERE rowid IN (SELECT rowid FROM archive_receipts "
                "WHERE finished IS NOT NULL ORDER BY finished DESC,rowid DESC LIMIT -1 OFFSET ?)");
            q.bind(1, archive_total_limit);
            q.exec();
        }
    } // namespace

    ArchiveReceiptRepository::ArchiveReceiptRepository(std::shared_ptr<UploadDatabase> database)
        : database_(std::move(database))
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        // The v1 ordinary upload tables remain usable by older releases.
        if (!db.execAndGet("SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN "
                           "('archive_meta','archive_receipts')")
                 .getInt())
        {
            db.exec("CREATE TABLE archive_meta(version INTEGER NOT NULL)");
            db.exec("INSERT INTO archive_meta VALUES(1)");
            db.exec(R"sql(CREATE TABLE archive_receipts(
                owner INTEGER NOT NULL,
                receipt_id BLOB NOT NULL CHECK(length(receipt_id)=16),
                fingerprint BLOB NOT NULL CHECK(length(fingerprint)=32),
                state TEXT NOT NULL CHECK(state IN ('RECEIVING','PUBLISHING','COMMITTED','PARTIAL','FAILED','IN_DOUBT')),
                archive_size INTEGER CHECK(archive_size>0),
                extracted_size INTEGER CHECK(extracted_size>=0),
                file_count INTEGER CHECK(file_count>=0),
                directory_count INTEGER CHECK(directory_count>=0),
                sha256 BLOB CHECK(length(sha256)=32),
                published_files INTEGER CHECK(published_files>0),
                error_code TEXT,
                created INTEGER NOT NULL CHECK(created>0),
                finished INTEGER CHECK(finished>0),
                expires INTEGER CHECK(expires>finished),
                PRIMARY KEY(owner,receipt_id),
                CHECK((state IN ('RECEIVING','PUBLISHING'))=(finished IS NULL)),
                CHECK((finished IS NULL)=(expires IS NULL)),
                CHECK((state='PARTIAL')=(published_files IS NOT NULL)),
                CHECK((state IN ('PARTIAL','FAILED','IN_DOUBT'))=(error_code IS NOT NULL)),
                CHECK((state IN ('PUBLISHING','COMMITTED'))=(sha256 IS NOT NULL)),
                CHECK((sha256 IS NULL)=(archive_size IS NULL) AND (sha256 IS NULL)=(extracted_size IS NULL)
                    AND (sha256 IS NULL)=(file_count IS NULL) AND (sha256 IS NULL)=(directory_count IS NULL))
            ))sql");
            db.exec("CREATE INDEX archive_receipts_expires ON archive_receipts(expires)");
            db.exec(
                "CREATE INDEX archive_receipts_owner_finished ON archive_receipts(owner,finished)");
            db.exec("CREATE INDEX archive_receipts_finished ON archive_receipts(finished)");
        }
        if (!db.execAndGet("SELECT count(*)=1 AND min(version)=1 FROM archive_meta").getInt())
            throw std::runtime_error("Incompatible archive receipt schema");
        db.exec("SELECT "
                "owner,receipt_id,fingerprint,state,archive_size,extracted_size,file_count,"
                "directory_count,sha256,published_files,error_code,created,finished,expires FROM "
                "archive_receipts LIMIT 0");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS archive_receipt_skips(
 owner INTEGER NOT NULL,receipt_id BLOB NOT NULL,
 skipped_files INTEGER NOT NULL CHECK(skipped_files>=0), skipped_bytes INTEGER NOT NULL CHECK(skipped_bytes>=0),
 PRIMARY KEY(owner,receipt_id),FOREIGN KEY(owner,receipt_id) REFERENCES archive_receipts(owner,receipt_id) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS archive_receipt_comparisons(
 owner INTEGER NOT NULL,receipt_id BLOB NOT NULL,
 policy TEXT NOT NULL CHECK(policy IN ('skip-identical','overwrite-if-different')),
 created_files INTEGER NOT NULL CHECK(created_files>=0), created_bytes INTEGER NOT NULL CHECK(created_bytes>=0), replaced_files INTEGER NOT NULL CHECK(replaced_files>=0), replaced_bytes INTEGER NOT NULL CHECK(replaced_bytes>=0),
 PRIMARY KEY(owner,receipt_id),FOREIGN KEY(owner,receipt_id) REFERENCES archive_receipts(owner,receipt_id) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS archive_receipt_incremental(
owner INTEGER NOT NULL,receipt_id BLOB NOT NULL, selected_files INTEGER NOT NULL CHECK(selected_files>=0), selected_bytes INTEGER NOT NULL CHECK(selected_bytes>=0),
hashed_bytes INTEGER NOT NULL CHECK(hashed_bytes>=0),plan_digest BLOB NOT NULL CHECK(length(plan_digest)=32),
PRIMARY KEY(owner,receipt_id),FOREIGN KEY(owner,receipt_id) REFERENCES archive_receipts(owner,receipt_id) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS archive_receipt_delta(
owner INTEGER NOT NULL,receipt_id BLOB NOT NULL,
destination_read INTEGER NOT NULL CHECK(destination_read>=0),
patched_files INTEGER NOT NULL CHECK(patched_files>=0),
reused_blocks INTEGER NOT NULL CHECK(reused_blocks>=0),
reused_bytes INTEGER NOT NULL CHECK(reused_bytes>=0),
literal_bytes INTEGER NOT NULL CHECK(literal_bytes>=0),
signature_bytes INTEGER NOT NULL CHECK(signature_bytes>=0),
instruction_bytes INTEGER NOT NULL CHECK(instruction_bytes>=0),
fallback_files INTEGER NOT NULL CHECK(fallback_files>=0),
PRIMARY KEY(owner,receipt_id),FOREIGN KEY(owner,receipt_id) REFERENCES archive_receipt_incremental(owner,receipt_id) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS archive_receipt_links(
             owner INTEGER NOT NULL,receipt_id BLOB NOT NULL,
             symbolic INTEGER NOT NULL,hard INTEGER NOT NULL,copied_symbolic INTEGER NOT NULL,copied_hard INTEGER NOT NULL,copied_bytes INTEGER NOT NULL,
             PRIMARY KEY(owner,receipt_id),FOREIGN KEY(owner,receipt_id) REFERENCES archive_receipts(owner,receipt_id) ON DELETE CASCADE))sql");
        tx.commit();
    }

    auto ArchiveReceiptRepository::find(std::int64_t owner, const std::string& id, std::int64_t now)
        -> std::optional<ArchiveReceiptRecord>
    {
        std::lock_guard lock(database_->mutex_);
        SQLite::Statement q(
            database_->db_,
            "SELECT "
            "state,created,finished,archive_size,extracted_size,file_count,directory_count,sha256,"
            "published_files,error_code,symbolic,hard,copied_symbolic,copied_hard,copied_bytes,"
            "skipped_files,skipped_bytes,policy,created_files,created_bytes,replaced_files,"
            "replaced_bytes,selected_files,selected_bytes,hashed_bytes,plan_digest,d.destination_"
            "read,d.patched_files,d.reused_blocks,d.reused_bytes,d.literal_bytes,d.signature_bytes,"
            "d.instruction_bytes,d.fallback_files "
            "FROM archive_receipts LEFT JOIN archive_receipt_links USING(owner,receipt_id) "
            "LEFT JOIN archive_receipt_incremental USING(owner,receipt_id) "
            "LEFT JOIN archive_receipt_delta d USING(owner,receipt_id) "
            "LEFT JOIN archive_receipt_comparisons USING(owner,receipt_id) "
            "LEFT JOIN archive_receipt_skips USING(owner,receipt_id) "
            "WHERE owner=? AND receipt_id=? AND (expires IS NULL OR expires>?)");
        q.bind(1, owner);
        blob(q, 2, id);
        q.bind(3, now);
        if (!q.executeStep())
            return {};
        ArchiveReceiptRecord r;
        r.owner_ = owner;
        r.id_ = id;
        r.state_ = q.getColumn(0).getString();
        r.created_ = q.getColumn(1).getInt64();
        r.finished_ = q.getColumn(2).getInt64();
        if (r.state_ == "COMMITTED")
        {
            if (!q.isColumnNull(10))
                r.links_ = readLinks(q, 10);
            r.size_ = q.getColumn(3).getInt64();
            r.extracted_ = q.getColumn(4).getInt64();
            r.files_ = q.getColumn(5).getInt64();
            r.directories_ = q.getColumn(6).getInt64();
            r.digest_ = q.getColumn(7).getString();
            if (!q.isColumnNull(15))
            {
                r.skipped_ = utils::compression::ArchiveSkipStats{
                    static_cast<std::uint64_t>(q.getColumn(15).getInt64()),
                    static_cast<std::uint64_t>(q.getColumn(16).getInt64())};
                if (!q.isColumnNull(17))
                {
                    auto& stats = *r.skipped_;
                    stats.policy_ =
                        utils::compression::comparisonPolicy(q.getColumn(17).getString());
                    stats.created_ = {static_cast<std::uint64_t>(q.getColumn(18).getInt64()),
                                      static_cast<std::uint64_t>(q.getColumn(19).getInt64())};
                    stats.replaced_ = {static_cast<std::uint64_t>(q.getColumn(20).getInt64()),
                                       static_cast<std::uint64_t>(q.getColumn(21).getInt64())};
                }
                if (r.links_ || !r.skipped_->valid(r.files_, r.extracted_))
                    throw std::runtime_error("Invalid skip statistics");
            }
        }
        if (!q.isColumnNull(22))
            r.incremental_ = readIncremental(q, 22, r.files_, r.extracted_, 26);
        r.published_ = q.getColumn(8).getInt64();
        if (!q.isColumnNull(9))
            r.error_ = q.getColumn(9).getString();
        return r;
    }

    auto ArchiveReceiptRepository::insert(const ArchiveReceiptRecord& r)
        -> std::optional<std::string>
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        expire(db, r.created_);
        SQLite::Statement existing(
            db, "SELECT fingerprint FROM archive_receipts WHERE owner=? AND receipt_id=?");
        existing.bind(1, r.owner_);
        blob(existing, 2, r.id_);
        if (existing.executeStep())
            return existing.getColumn(0).getString();
        SQLite::Statement q(
            db, "INSERT INTO archive_receipts(owner,receipt_id,fingerprint,state,created) "
                "VALUES(?,?,?,'RECEIVING',?)");
        q.bind(1, r.owner_);
        blob(q, 2, r.id_);
        blob(q, 3, r.fingerprint_);
        q.bind(4, r.created_);
        q.exec();
        tx.commit();
        return {};
    }

    void ArchiveReceiptRepository::save(const ArchiveReceiptRecord& r, const std::string& previous)
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement q(
            db, "UPDATE archive_receipts SET "
                "state=?,archive_size=?,extracted_size=?,file_count=?,directory_count=?,"
                "sha256=?,published_files=?,error_code=?,finished=?,expires=? WHERE owner=? AND "
                "receipt_id=? AND state=?");
        q.bind(1, r.state_);
        if (!r.digest_.empty())
        {
            q.bind(2, static_cast<std::int64_t>(r.size_));
            q.bind(3, static_cast<std::int64_t>(r.extracted_));
            q.bind(4, static_cast<std::int64_t>(r.files_));
            q.bind(5, static_cast<std::int64_t>(r.directories_));
            blob(q, 6, r.digest_);
        }
        if (r.published_)
            q.bind(7, static_cast<std::int64_t>(r.published_));
        if (!r.error_.empty())
            q.bind(8, r.error_);
        if (r.finished_)
        {
            q.bind(9, r.finished_);
            q.bind(10, r.expires_);
        }
        q.bind(11, r.owner_);
        blob(q, 12, r.id_);
        q.bind(13, previous);
        if (q.exec() != 1)
            throw std::runtime_error("Stale archive receipt");
        if (r.state_ == "COMMITTED" && r.skipped_)
        {
            SQLite::Statement stats(db, "INSERT INTO archive_receipt_skips VALUES(?,?,?,?)");
            stats.bind(1, r.owner_);
            blob(stats, 2, r.id_);
            stats.bind(3, static_cast<std::int64_t>(r.skipped_->files_));
            stats.bind(4, static_cast<std::int64_t>(r.skipped_->bytes_));
            stats.exec();
            const auto& counts = *r.skipped_;
            if (comparesExisting(counts.policy_))
            {
                SQLite::Statement save(
                    db, "INSERT INTO archive_receipt_comparisons VALUES(?,?,?,?,?,?,?)");
                save.bind(1, r.owner_);
                blob(save, 2, r.id_);
                save.bind(3, std::string(comparisonName(counts.policy_)));
                save.bind(4, static_cast<std::int64_t>(counts.created_.files_));
                save.bind(5, static_cast<std::int64_t>(counts.created_.bytes_));
                save.bind(6, static_cast<std::int64_t>(counts.replaced_.files_));
                save.bind(7, static_cast<std::int64_t>(counts.replaced_.bytes_));
                save.exec();
            }
        }

        if (r.state_ == "COMMITTED" && r.incremental_)
        {
            SQLite::Statement stats(db,
                                    "INSERT INTO archive_receipt_incremental VALUES(?,?,?,?,?,?)");
            stats.bind(1, r.owner_);
            blob(stats, 2, r.id_);
            bindIncremental(stats, 3, *r.incremental_);
            stats.exec();
            if (r.incremental_->delta_)
            {
                SQLite::Statement d(
                    db, "INSERT INTO archive_receipt_delta VALUES(?,?,?,?,?,?,?,?,?,?)");
                d.bind(1, r.owner_);
                blob(d, 2, r.id_);
                bindDelta(d, 3, *r.incremental_);
                d.exec();
            }
        }
        if (r.state_ == "COMMITTED" && r.links_)
        {
            SQLite::Statement stats(db, "INSERT INTO archive_receipt_links VALUES(?,?,?,?,?,?,?)");
            stats.bind(1, r.owner_);
            blob(stats, 2, r.id_);
            bindLinks(stats, 3, *r.links_);
            stats.exec();
        }
        if (r.finished_)
        {
            trim(db, r.owner_);
            trimAll(db);
        }
        tx.commit();
    }

    void ArchiveReceiptRepository::recover(std::int64_t now, std::int64_t expires)
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        expire(db, now);
        SQLite::Statement q(db, "UPDATE archive_receipts SET state=CASE state WHEN 'RECEIVING' "
                                "THEN 'FAILED' ELSE 'IN_DOUBT' END,"
                                "error_code=CASE state WHEN 'RECEIVING' THEN 'UPLOAD_FAILED' ELSE "
                                "'PUBLICATION_UNCERTAIN' END,"
                                "archive_size=NULL,extracted_size=NULL,file_count=NULL,directory_"
                                "count=NULL,sha256=NULL,"
                                "finished=?,expires=? WHERE state IN ('RECEIVING','PUBLISHING')");
        q.bind(1, now);
        q.bind(2, expires);
        q.exec();
        SQLite::Statement excess(
            db, "SELECT owner FROM archive_receipts GROUP BY owner HAVING count(*)>?");
        excess.bind(1, archive_owner_limit);
        std::vector<std::int64_t> owners;
        while (excess.executeStep())
            owners.push_back(excess.getColumn(0).getInt64());
        for (auto owner : owners)
            trim(db, owner);
        trimAll(db);
        tx.commit();
    }

    void ArchiveReceiptRepository::purge(std::int64_t now)
    {
        std::lock_guard lock(database_->mutex_);
        expire(database_->db_, now);
    }
} // namespace netdisk::repository::sqlite
