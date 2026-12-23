#include "netdisk-cpp/repository/sqlite/TransferTaskRepository.hpp"
#include "ArchiveIncrementalStats.hpp"
#include "ArchiveLinkStats.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace netdisk::repository::sqlite
{
    namespace
    {
        constexpr std::array states{"QUEUED", "RUNNING", "STOPPING", "SUCCEEDED",
                                    "FAILED", "STOPPED", "UNCERTAIN"};
        constexpr std::array phases{"ACCEPTED", "EXECUTING", "COMMIT_READY", "FINISHED"};

        void blob(SQLite::Statement& q, int i, const std::string& bytes)
        {
            q.bind(i, bytes.data(), static_cast<int>(bytes.size()));
        }
        void clean(SQLite::Database& db, std::int64_t now)
        {
            SQLite::Statement q(db, "DELETE FROM transfer_tasks WHERE expires<=?");
            q.bind(1, now);
            q.exec();
        }
        void limitOwner(SQLite::Database& db, std::int64_t owner)
        {
            SQLite::Statement personal(
                db,
                "DELETE FROM transfer_tasks WHERE sequence IN (SELECT sequence FROM transfer_tasks "
                "WHERE owner=? AND finished IS NOT NULL ORDER BY finished DESC,sequence DESC LIMIT "
                "-1 OFFSET ?)");
            personal.bind(1, owner);
            personal.bind(2, task_owner_limit);
            personal.exec();
        }
        void limitTotal(SQLite::Database& db)
        {
            SQLite::Statement all(
                db,
                "DELETE FROM transfer_tasks WHERE sequence IN (SELECT sequence FROM transfer_tasks "
                "WHERE finished IS NOT NULL ORDER BY finished DESC,sequence DESC LIMIT -1 OFFSET "
                "?)");
            all.bind(1, task_total_limit);
            all.exec();
        }
        void bindReceipt(SQLite::Statement& q, int i, const ArchiveReceipt& receipt)
        {
            q.bind(i, static_cast<std::int64_t>(receipt.archive_size_));
            q.bind(i + 1, static_cast<std::int64_t>(receipt.extracted_size_));
            q.bind(i + 2, static_cast<std::int64_t>(receipt.files_));
            q.bind(i + 3, static_cast<std::int64_t>(receipt.directories_));
            blob(q, i + 4, receipt.digest_);
        }
        auto receipt(SQLite::Statement& q, int i) -> ArchiveReceipt
        {
            ArchiveReceipt r;
            for (auto* field : {&r.archive_size_, &r.extracted_size_, &r.files_, &r.directories_})
                *field = q.getColumn(i++).getInt64();
            r.digest_ = q.getColumn(i).getString();
            return r;
        }
        void update(SQLite::Database& db, const TransferTaskRecord& row)
        {
            if (!row.info_.resume_id_.empty())
            {
                SQLite::Statement rec(
                    db,
                    "UPDATE transfer_task_recovery SET held_files=?,held_bytes=? WHERE sequence=?");
                rec.bind(1, static_cast<std::int64_t>(row.info_.retained_files_));
                rec.bind(2, static_cast<std::int64_t>(row.info_.retained_bytes_));
                rec.bind(3, row.sequence_);
                rec.exec();
            }

            const auto& info = row.info_;
            SQLite::Statement q(db,
                                R"sql(UPDATE transfer_tasks SET state=?,phase=?,revision=revision+1,
                started=?,finished=?,expires=?,error_code=?,transferred_bytes=?,processed_bytes=?,
                processed_files=?,total_files=?,received_files=?,published_files=?,digest_verified=?,
                receipt_id=?,receipt_recovered=?,archive_size=?,extracted_size=?,file_count=?,
                directory_count=?,sha256=?,incomplete=?
                WHERE sequence=? AND owner=? AND task_id=? AND revision=?)sql");
            q.bind(1, states.at(static_cast<unsigned>(info.state_)));
            q.bind(2, phases.at(static_cast<unsigned>(row.phase_)));
            if (info.started_)
                q.bind(3, info.started_);
            if (info.finished_)
                q.bind(4, info.finished_);
            if (row.expires_)
                q.bind(5, row.expires_);
            q.bind(6, info.error_);
            q.bind(7, static_cast<std::int64_t>(info.transferred_));
            q.bind(8, static_cast<std::int64_t>(info.processed_));
            q.bind(9, static_cast<std::int64_t>(info.files_));
            if (info.count_)
                q.bind(10, static_cast<std::int64_t>(*info.count_));
            if (info.received_)
                q.bind(11, static_cast<std::int64_t>(*info.received_));
            if (info.published_)
                q.bind(12, static_cast<std::int64_t>(*info.published_));
            q.bind(13, static_cast<int>(info.digest_verified_));
            if (!info.receipt_id_.empty())
                blob(q, 14, info.receipt_id_);
            q.bind(15, static_cast<int>(info.recovered_));
            if (info.receipt_)
                bindReceipt(q, 16, *info.receipt_);
            q.bind(21, static_cast<int>(info.progress_incomplete_));
            q.bind(22, row.sequence_);
            q.bind(23, row.owner_);
            q.bind(24, info.id_);
            q.bind(25, row.revision_);
            if (q.exec() != 1)
                throw std::runtime_error("Stale transfer task");
            if (skipsExisting(info.conflict_) && info.receipt_)
            {
                const auto& skipped = info.receipt_->skipped_.value();
                SQLite::Statement save(db, "UPDATE transfer_task_skips SET "
                                           "skipped_files=?,skipped_bytes=? WHERE sequence=?");
                save.bind(1, static_cast<std::int64_t>(skipped.files_));
                save.bind(2, static_cast<std::int64_t>(skipped.bytes_));
                save.bind(3, row.sequence_);
                if (save.exec() != 1)
                    throw std::runtime_error("Missing skip policy");
                if (comparesExisting(info.conflict_))
                {
                    SQLite::Statement counts(db, "UPDATE transfer_task_comparisons SET "
                                                 "created_files=?,created_bytes=?,replaced_files=?,"
                                                 "replaced_bytes=? WHERE sequence=? AND policy=?");
                    counts.bind(1, static_cast<std::int64_t>(skipped.created_.files_));
                    counts.bind(2, static_cast<std::int64_t>(skipped.created_.bytes_));
                    counts.bind(3, static_cast<std::int64_t>(skipped.replaced_.files_));
                    counts.bind(4, static_cast<std::int64_t>(skipped.replaced_.bytes_));
                    counts.bind(5, row.sequence_);
                    counts.bind(6, std::string(comparisonName(skipped.policy_)));
                    if (counts.exec() != 1)
                        throw std::runtime_error("Missing comparison policy");
                }
            }
            const auto* result = row.check_      ? &row.check_->expected_
                                 : info.receipt_ ? &*info.receipt_
                                                 : nullptr;

            if (result && result->incremental_)
            {
                SQLite::Statement stats(
                    db, "INSERT OR REPLACE INTO transfer_task_incremental VALUES(?,?,?,?,?)");
                stats.bind(1, row.sequence_);
                bindIncremental(stats, 2, *result->incremental_);
                stats.exec();
                if (result->incremental_->delta_)
                {
                    SQLite::Statement d(
                        db, "INSERT OR REPLACE INTO transfer_task_delta VALUES(?,?,?,?,?,?,?,?,?)");
                    d.bind(1, row.sequence_);
                    bindDelta(d, 2, *result->incremental_);
                    d.exec();
                }
            }
            else
            {
                SQLite::Statement erase(db,
                                        "DELETE FROM transfer_task_incremental WHERE sequence=?");
                erase.bind(1, row.sequence_);
                erase.exec();
            }
            if (result && result->links_)
            {
                SQLite::Statement stats(
                    db, "INSERT OR REPLACE INTO transfer_task_links VALUES(?,?,?,?,?,?,?)");
                stats.bind(1, row.sequence_);
                bindLinks(stats, 2, *result->links_);
                stats.bind(7, static_cast<int>(result->allow_copy_));
                stats.exec();
            }
            else if (row.phase_ == TaskPhase::finished)
            {
                SQLite::Statement erase(db, "DELETE FROM transfer_task_links WHERE sequence=?");
                erase.bind(1, row.sequence_);
                erase.exec();
            }
            if (row.check_ && row.phase_ == TaskPhase::commit_ready)
            {
                SQLite::Statement check(db,
                                        "INSERT INTO transfer_task_checks VALUES(?,?,?,?,?,?,?,?)");
                check.bind(1, row.sequence_);
                check.bind(2, static_cast<int>(row.check_->port_));
                blob(check, 3, row.check_->fingerprint_);
                bindReceipt(check, 4, row.check_->expected_);
                check.exec();
            }
            if (row.phase_ == TaskPhase::finished && !row.check_)
            {
                SQLite::Statement erase(db, "DELETE FROM transfer_task_checks WHERE sequence=?");
                erase.bind(1, row.sequence_);
                erase.exec();
            }
        }

        void validate(const TransferTaskRecord& row)
        {
            const auto& info = row.info_;
            const bool upload = info.kind_ == TaskKind::batch_upload;
            const bool verified = info.verified_https_ || info.peer_protocol_ == PeerProtocol::grpc;
            const bool finished = row.phase_ == TaskPhase::finished;
            const bool ready = row.phase_ == TaskPhase::commit_ready;
            const bool terminal =
                info.state_ == TaskState::succeeded || info.state_ == TaskState::failed ||
                info.state_ == TaskState::uncertain || info.state_ == TaskState::stopped;
            if (info.created_ <= 0 || info.id_.size() != 32 ||
                info.id_.find_first_not_of("0123456789abcdef") != std::string::npos ||
                upload != info.peer_protocol_.has_value() || (upload && info.pull_protocol_) ||
                (info.verified_https_ && info.peer_protocol_ != PeerProtocol::https) ||
                (ready && !verified) || finished != terminal ||
                (finished && row.expires_ <= info.finished_))
                throw std::runtime_error("Inconsistent transfer task record");

            const auto matches = [&](const ArchiveReceipt& r)
            {
                return r.digest_.size() == 32 && r.files_ == info.files_ &&
                       r.archive_size_ == info.transferred_ && r.extracted_size_ == info.processed_;
            };
            const bool pending =
                !info.receipt_id_.empty() && (ready || info.state_ == TaskState::uncertain);
            const bool confirmed =
                (verified || info.pull_protocol_) && info.state_ == TaskState::succeeded;
            if (row.check_.has_value() != pending ||
                (row.check_ && (!verified || !matches(row.check_->expected_))) ||
                info.receipt_.has_value() != confirmed ||
                (info.receipt_ && !matches(*info.receipt_)))
                throw std::runtime_error("Inconsistent transfer task receipt");
        }

        auto readAll(SQLite::Database& db) -> TaskRecords
        {
            SQLite::Statement q(db, R"sql(SELECT t.sequence,owner,task_id,kind,state,phase,revision,
                created,started,finished,expires,error_code,peer_protocol,pull_protocol,verified_https,confirmed,
                transferred_bytes,processed_bytes,processed_files,total_files,received_files,published_files,
                digest_verified,receipt_id,receipt_recovered,t.archive_size,t.extracted_size,t.file_count,
                t.directory_count,t.sha256,incomplete,c.peer_port,c.peer_fingerprint,c.archive_size,
                c.extracted_size,c.file_count,c.directory_count,c.sha256,h.sequence,n.display_name,n.name_version,
l.symbolic,l.hard,l.copied_symbolic,l.copied_hard,l.copied_bytes,l.allow_copy,s.sequence,s.skipped_files,s.skipped_bytes,b.policy,b.created_files,b.created_bytes,b.replaced_files,b.replaced_bytes,i.selected_files,i.selected_bytes,i.hashed_bytes,i.plan_digest,r.proxy_type,r.hello_bytes,d.destination_read,d.patched_files,d.reused_blocks,d.reused_bytes,d.literal_bytes,d.signature_bytes,d.instruction_bytes,d.fallback_files,z.resume_id,z.previous_task,z.fingerprint,z.held_files,z.held_bytes,limits.bytes_per_second,limits.version FROM transfer_tasks t
LEFT JOIN transfer_task_limits limits ON limits.sequence=t.sequence
LEFT JOIN transfer_task_recovery z ON z.sequence=t.sequence
LEFT JOIN transfer_task_delta d ON d.sequence=t.sequence
LEFT JOIN transfer_task_network r ON r.sequence=t.sequence
LEFT JOIN transfer_task_incremental i ON i.sequence=t.sequence
LEFT JOIN transfer_task_comparisons b ON b.sequence=t.sequence
LEFT JOIN transfer_task_skips s ON s.sequence=t.sequence
LEFT JOIN transfer_task_links l ON l.sequence=t.sequence
                LEFT JOIN transfer_task_names n ON n.sequence=t.sequence
                LEFT JOIN transfer_task_hidden h ON h.sequence=t.sequence
                LEFT JOIN transfer_task_checks c ON c.sequence=t.sequence ORDER BY t.sequence)sql");
            TaskRecords rows;
            while (q.executeStep())
            {
                auto& row = rows.emplace_back();
                auto& info = row.info_;
                auto number = [&](int i) { return q.getColumn(i).getInt64(); };
                auto text = [&](int i) { return q.getColumn(i).getString(); };
                row.sequence_ = number(0);
                row.owner_ = number(1);
                info.id_ = text(2);
                info.kind_ = static_cast<TaskKind>(number(3));
                auto state = std::ranges::find(states, text(4));
                auto phase = std::ranges::find(phases, text(5));
                if (state == states.end() || phase == phases.end())
                    throw std::runtime_error("Invalid task state");
                info.state_ = static_cast<TaskState>(state - states.begin());
                row.phase_ = static_cast<TaskPhase>(phase - phases.begin());
                row.revision_ = number(6);
                info.created_ = number(7);
                info.started_ = number(8);
                info.finished_ = number(9);
                row.expires_ = number(10);
                info.error_ = text(11);
                if (!q.isColumnNull(12))
                    info.peer_protocol_ = static_cast<PeerProtocol>(number(12));
                if (!q.isColumnNull(13))
                    info.pull_protocol_ = static_cast<PeerProtocol>(number(13));
                info.verified_https_ = number(14);
                info.conflict_ =
                    utils::compression::archiveConflict(number(15) != 0, !q.isColumnNull(47));
                if (!q.isColumnNull(50))
                {
                    if (!skipsExisting(info.conflict_))
                        throw std::runtime_error("Missing skip flag");
                    info.conflict_ = utils::compression::comparisonPolicy(text(50));
                }
                info.transferred_ = number(16);
                info.processed_ = number(17);
                info.files_ = number(18);
                if (!q.isColumnNull(19))
                    info.count_ = number(19);
                if (!q.isColumnNull(20))
                    info.received_ = number(20);
                if (!q.isColumnNull(21))
                    info.published_ = number(21);
                info.digest_verified_ = number(22);
                if (!q.isColumnNull(23))
                    info.receipt_id_ = text(23);
                info.recovered_ = number(24);
                if (!q.isColumnNull(25))
                    info.receipt_ = receipt(q, 25);
                info.progress_incomplete_ = number(30);
                if (!q.isColumnNull(31))
                    row.check_ =
                        TaskCheck{static_cast<std::uint16_t>(number(31)), text(32), receipt(q, 33)};

                if (!q.isColumnNull(55))
                {
                    auto* result = row.check_      ? &row.check_->expected_
                                   : info.receipt_ ? &*info.receipt_
                                                   : nullptr;
                    if (!result || !comparesExisting(info.conflict_))
                        throw std::runtime_error("Unexpected incremental task");
                    result->incremental_ =
                        readIncremental(q, 55, result->files_, result->extracted_size_, 61);
                }
                if (!q.isColumnNull(41))
                {
                    auto* result = row.check_      ? &row.check_->expected_
                                   : info.receipt_ ? &*info.receipt_
                                                   : nullptr;
                    if (result)
                    {
                        result->links_ = readLinks(q, 41);
                        result->allow_copy_ = number(46) != 0;
                    }
                }
                if (skipsExisting(info.conflict_))
                {
                    if (row.check_)
                        row.check_->expected_.expected_policy_ = info.conflict_;
                    if (info.receipt_.has_value() == q.isColumnNull(48))
                        throw std::runtime_error("Inconsistent skip statistics");
                    if (info.receipt_)
                    {
                        auto& receipt = *info.receipt_;
                        receipt.skipped_ = utils::compression::ArchiveSkipStats{
                            static_cast<std::uint64_t>(number(48)),
                            static_cast<std::uint64_t>(number(49))};
                        if (comparesExisting(info.conflict_))
                        {
                            if (q.isColumnNull(51))
                                throw std::runtime_error("Missing comparison result");
                            auto& stats = *receipt.skipped_;
                            stats.policy_ = info.conflict_;
                            stats.created_ = {static_cast<std::uint64_t>(number(51)),
                                              static_cast<std::uint64_t>(number(52))};
                            stats.replaced_ = {static_cast<std::uint64_t>(number(53)),
                                               static_cast<std::uint64_t>(number(54))};
                        }
                        if (receipt.links_ ||
                            !receipt.skipped_->valid(receipt.files_, receipt.extracted_size_))
                            throw std::runtime_error("Invalid skip statistics");
                    }
                }
                info.instance_id_ = newTaskInstance();
                if (!q.isColumnNull(59))
                {
                    info.proxy_type_ = text(59);
                    const auto bytes = number(60);
                    if ((!info.proxy_type_.empty() && info.proxy_type_ != "socks5" &&
                         info.proxy_type_ != "http") ||
                        (bytes && (bytes < 64 || bytes > 16384)))
                        throw std::runtime_error("Invalid task network settings");
                    info.hello_bytes_ = static_cast<unsigned>(bytes);
                }
                info.hidden_ = !q.isColumnNull(38);
                if (!q.isColumnNull(40))
                {
                    const auto version = number(40);
                    info.display_name_ = text(39);
                    if (version <= 0 || !std::in_range<std::uint32_t>(version) ||
                        info.display_name_.size() > 256)
                        throw std::runtime_error("Invalid task name");
                    info.name_version_ = static_cast<std::uint32_t>(version);
                }

                if (!q.isColumnNull(74))
                {
                    const auto version = number(75);
                    info.limit_ = number(74);
                    if (!std::in_range<std::uint32_t>(version) || !version ||
                        info.limit_ > 9007199254740991ULL)
                        throw std::runtime_error("Invalid transfer limit");
                    info.limit_version_ = static_cast<std::uint32_t>(version);
                }
                if (!q.isColumnNull(69))
                {
                    info.resume_id_ = text(69);
                    info.previous_task_ = text(70);
                    info.resume_fingerprint_ = text(71);
                    info.retained_files_ = number(72);
                    info.retained_bytes_ = number(73);
                    info.can_resume_ =
                        (info.state_ == TaskState::failed || info.state_ == TaskState::stopped) &&
                        !info.published_.value_or(0);
                }
                if (info.hidden_ &&
                    (row.phase_ != TaskPhase::finished || info.state_ == TaskState::uncertain))
                    throw std::runtime_error("Invalid hidden transfer task");
                validate(row);
                info.restored_ = true;
            }
            return rows;
        }
    } // namespace

    TransferTaskRepository::TransferTaskRepository(std::shared_ptr<UploadDatabase> database)
        : database_(std::move(database))
    {
        std::lock_guard lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        if (!db.execAndGet("SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN "
                           "('task_meta','transfer_tasks','transfer_task_checks')")
                 .getInt())
        {
            db.exec(R"sql(
                CREATE TABLE task_meta(version INTEGER NOT NULL);
                INSERT INTO task_meta VALUES(1);
                CREATE TABLE transfer_tasks(
                    sequence INTEGER PRIMARY KEY AUTOINCREMENT,owner INTEGER NOT NULL,
                    task_id TEXT NOT NULL CHECK(length(task_id)=32),kind INTEGER NOT NULL CHECK(kind IN (0,1)),
                    state TEXT NOT NULL DEFAULT 'QUEUED',phase TEXT NOT NULL DEFAULT 'ACCEPTED',
                    revision INTEGER NOT NULL DEFAULT 0,created INTEGER NOT NULL,started INTEGER,
                    finished INTEGER,expires INTEGER,error_code TEXT NOT NULL DEFAULT '',
                    peer_protocol INTEGER CHECK(peer_protocol IN (0,1)),pull_protocol INTEGER CHECK(pull_protocol IN (0,1)),
                    verified_https INTEGER NOT NULL,confirmed INTEGER NOT NULL,
                    transferred_bytes INTEGER NOT NULL DEFAULT 0,processed_bytes INTEGER NOT NULL DEFAULT 0,
                    processed_files INTEGER NOT NULL DEFAULT 0,total_files INTEGER,received_files INTEGER,
                    published_files INTEGER,digest_verified INTEGER NOT NULL DEFAULT 0,
                    receipt_id BLOB CHECK(length(receipt_id)=16),receipt_recovered INTEGER NOT NULL DEFAULT 0,
                    archive_size INTEGER,extracted_size INTEGER,file_count INTEGER,directory_count INTEGER,
                    sha256 BLOB CHECK(length(sha256)=32),incomplete INTEGER NOT NULL DEFAULT 0,
                    UNIQUE(owner,task_id),CHECK((phase='FINISHED')=(finished IS NOT NULL)),
                    CHECK((finished IS NULL)=(expires IS NULL)));
                CREATE INDEX tasks_owner_finished ON transfer_tasks(owner,finished,sequence);
                CREATE INDEX tasks_finished ON transfer_tasks(finished,sequence);
                CREATE INDEX tasks_expires ON transfer_tasks(expires);
                CREATE TABLE transfer_task_checks(
                    sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
                    peer_port INTEGER NOT NULL CHECK(peer_port BETWEEN 1 AND 65535),
                    peer_fingerprint BLOB NOT NULL CHECK(length(peer_fingerprint)=32),
                    archive_size INTEGER NOT NULL CHECK(archive_size>0),extracted_size INTEGER NOT NULL,
                    file_count INTEGER NOT NULL,directory_count INTEGER NOT NULL,
                    sha256 BLOB NOT NULL CHECK(length(sha256)=32));
            )sql");
        }
        if (!db.execAndGet("SELECT count(*)=1 AND min(version)=1 FROM task_meta").getInt())
            throw std::runtime_error("Incompatible transfer task schema");
        db.exec(R"sql(
CREATE TABLE IF NOT EXISTS transfer_task_recovery(
sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
resume_id TEXT NOT NULL,previous_task TEXT NOT NULL,fingerprint BLOB NOT NULL,held_files INTEGER NOT NULL DEFAULT 0,held_bytes INTEGER NOT NULL DEFAULT 0);
            CREATE TABLE IF NOT EXISTS transfer_task_network(
sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
proxy_type TEXT NOT NULL CHECK(proxy_type IN ('','http','socks5')),
hello_bytes INTEGER NOT NULL CHECK(hello_bytes=0 OR hello_bytes BETWEEN 64 AND 16384));
CREATE TABLE IF NOT EXISTS transfer_task_limits(
    sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
    bytes_per_second INTEGER NOT NULL CHECK(bytes_per_second BETWEEN 0 AND 9007199254740991),
    version INTEGER NOT NULL CHECK(version BETWEEN 1 AND 4294967295));
CREATE TABLE IF NOT EXISTS transfer_task_names(
                sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
                display_name TEXT NOT NULL,
                name_version INTEGER NOT NULL CHECK(name_version BETWEEN 1 AND 4294967295)))sql");
        db.exec(
            "CREATE TABLE IF NOT EXISTS transfer_task_hidden("
            "sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE)");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS transfer_task_skips(
 sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
 skipped_files INTEGER CHECK(skipped_files>=0),skipped_bytes INTEGER CHECK(skipped_bytes>=0),
 CHECK((skipped_files IS NULL)=(skipped_bytes IS NULL))))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS transfer_task_comparisons(
 sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
 policy TEXT NOT NULL CHECK(policy IN ('skip-identical','overwrite-if-different')),
 created_files INTEGER  CHECK(created_files>=0), created_bytes INTEGER  CHECK(created_bytes>=0), replaced_files INTEGER  CHECK(replaced_files>=0), replaced_bytes INTEGER  CHECK(replaced_bytes>=0),CHECK((created_files IS NULL)=(created_bytes IS NULL) AND (created_files IS NULL)=(replaced_files IS NULL) AND (created_files IS NULL)=(replaced_bytes IS NULL))))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS transfer_task_incremental(
sequence INTEGER NOT NULL, selected_files INTEGER NOT NULL CHECK(selected_files>=0), selected_bytes INTEGER NOT NULL CHECK(selected_bytes>=0),
hashed_bytes INTEGER NOT NULL CHECK(hashed_bytes>=0),plan_digest BLOB NOT NULL CHECK(length(plan_digest)=32),
PRIMARY KEY(sequence),FOREIGN KEY(sequence) REFERENCES transfer_tasks(sequence) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS transfer_task_delta(
sequence INTEGER NOT NULL,
destination_read INTEGER NOT NULL CHECK(destination_read>=0),
patched_files INTEGER NOT NULL CHECK(patched_files>=0),
reused_blocks INTEGER NOT NULL CHECK(reused_blocks>=0),
reused_bytes INTEGER NOT NULL CHECK(reused_bytes>=0),
literal_bytes INTEGER NOT NULL CHECK(literal_bytes>=0),
signature_bytes INTEGER NOT NULL CHECK(signature_bytes>=0),
instruction_bytes INTEGER NOT NULL CHECK(instruction_bytes>=0),
fallback_files INTEGER NOT NULL CHECK(fallback_files>=0),
PRIMARY KEY(sequence),FOREIGN KEY(sequence) REFERENCES transfer_task_incremental(sequence) ON DELETE CASCADE))sql");
        db.exec(R"sql(CREATE TABLE IF NOT EXISTS transfer_task_links(
             sequence INTEGER PRIMARY KEY REFERENCES transfer_tasks(sequence) ON DELETE CASCADE,
             symbolic INTEGER NOT NULL,hard INTEGER NOT NULL,copied_symbolic INTEGER NOT NULL,copied_hard INTEGER NOT NULL,copied_bytes INTEGER NOT NULL,
             allow_copy INTEGER NOT NULL CHECK(allow_copy IN (0,1))))sql");
        tx.commit();
    }

    auto TransferTaskRepository::insert(TransferTaskRecord& row) -> bool
    {
        std::lock_guard database_lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        const auto& info = row.info_;
        clean(db, info.created_);
        SQLite::Statement q(
            db, "INSERT INTO transfer_tasks(owner,task_id,kind,created,peer_protocol,pull_protocol,"
                "verified_https,confirmed) VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(owner,task_id) DO "
                "NOTHING");
        q.bind(1, row.owner_);
        q.bind(2, info.id_);
        q.bind(3, static_cast<int>(info.kind_));
        q.bind(4, info.created_);
        if (info.peer_protocol_)
            q.bind(5, static_cast<int>(*info.peer_protocol_));
        if (info.pull_protocol_)
            q.bind(6, static_cast<int>(*info.pull_protocol_));
        q.bind(7, static_cast<int>(info.verified_https_));
        q.bind(8, static_cast<int>(info.conflict_ ==
                                   utils::compression::ArchiveConflictPolicy::overwrite));
        if (!q.exec())
            return false;
        row.sequence_ = db.getLastInsertRowid();
        if (skipsExisting(info.conflict_))
        {
            SQLite::Statement skip(db, "INSERT INTO transfer_task_skips(sequence) VALUES(?)");
            skip.bind(1, row.sequence_);
            skip.exec();
            if (comparesExisting(info.conflict_))
            {
                SQLite::Statement policy(
                    db, "INSERT INTO transfer_task_comparisons(sequence,policy) VALUES(?,?)");
                policy.bind(1, row.sequence_);
                policy.bind(2, std::string(comparisonName(info.conflict_)));
                policy.exec();
            }
        }

        if (!info.resume_id_.empty())
        {
            SQLite::Statement rec(
                db,
                "INSERT INTO transfer_task_recovery(sequence,resume_id,previous_task,fingerprint) "
                "VALUES(?,?,?,?)");
            rec.bind(1, row.sequence_);
            rec.bind(2, info.resume_id_);
            rec.bind(3, info.previous_task_);
            rec.bind(4, info.resume_fingerprint_);
            rec.exec();
        }
        if (info.hello_bytes_)
        {
            SQLite::Statement route(
                db,
                "INSERT INTO transfer_task_network(sequence,proxy_type,hello_bytes) VALUES(?,?,?)");
            route.bind(1, row.sequence_);
            route.bind(2, info.proxy_type_);
            route.bind(3, static_cast<int>(*info.hello_bytes_));
            if (route.exec() != 1)
                throw std::runtime_error("Failed to store task network settings");
        }
        if (info.limit_version_)
        {
            SQLite::Statement rate(
                db, "INSERT INTO transfer_task_limits(sequence,bytes_per_second,version) "
                    "VALUES(?,?,?)");
            rate.bind(1, row.sequence_);
            rate.bind(2, static_cast<std::int64_t>(info.limit_));
            rate.bind(3, static_cast<std::int64_t>(info.limit_version_));
            if (rate.exec() != 1)
                throw std::runtime_error("Failed to store transfer limit");
        }
        if (!info.display_name_.empty())
        {
            SQLite::Statement name(
                db, "INSERT INTO transfer_task_names(sequence,display_name,name_version) "
                    "VALUES(?,?,1)");
            name.bind(1, row.sequence_);
            name.bind(2, info.display_name_);
            if (name.exec() != 1)
                throw std::runtime_error("Failed to store task name");
        }
        tx.commit();
        std::lock_guard lock(mutex_);
        expire(info.created_);
        rows_.insert_or_assign(Key{row.owner_, info.id_}, row);
        return true;
    }
    void TransferTaskRepository::save(TransferTaskRecord& row)
    {
        std::lock_guard database_lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        update(db, row);
        if (row.expires_)
        {
            limitOwner(db, row.owner_);
            limitTotal(db);
        }
        tx.commit();
        ++row.revision_;
        std::lock_guard lock(mutex_);
        publishExecution(rows_.at(Key{row.owner_, row.info_.id_}), row);
        if (row.expires_)
            trim(row.owner_);
    }
    void TransferTaskRepository::recover(std::int64_t now)
    {
        std::lock_guard database_lock(database_->mutex_);
        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        clean(db, now);
        auto rows = readAll(db);
        bool changed = false;
        for (auto& row : rows)
            if (row.phase_ != TaskPhase::finished)
            {
                recoverInterrupted(row, now);
                update(db, row);
                changed = true;
            }
        if (changed)
        {
            // Apply every per-account limit before trimming the global history.
            for (const auto& row : rows)
                if (row.info_.finished_ == now)
                    limitOwner(db, row.owner_);
            limitTotal(db);
            rows = readAll(db);
        }
        tx.commit();
        std::lock_guard lock(mutex_);
        rows_.clear();
        for (auto& row : rows)
            rows_.emplace(Key{row.owner_, row.info_.id_}, std::move(row));
    }
    auto TransferTaskRepository::setRate(std::int64_t owner, TaskRateChange change,
                                         std::int64_t now) -> TaskNameResult
    {
        std::lock_guard database_lock(database_->mutex_);
        const Key key{owner, change.id_};
        {
            std::lock_guard lock(mutex_);
            const auto result = planRate(key, change, now);
            if (result != TaskNameResult::changed)
                return result;
        }

        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement q(
            db, change.expected_version_
                    ? "UPDATE transfer_task_limits SET bytes_per_second=?,version=version+1 "
                      "WHERE sequence=? AND version=?"
                    : "INSERT INTO transfer_task_limits(bytes_per_second,sequence,version) "
                      "VALUES(?,?,1) ON CONFLICT(sequence) DO NOTHING");
        q.bind(1, static_cast<std::int64_t>(change.rate_));
        q.bind(2, change.sequence_);
        if (change.expected_version_)
            q.bind(3, static_cast<std::int64_t>(change.expected_version_));
        if (q.exec() != 1)
            return TaskNameResult::conflict;
        tx.commit();
        std::lock_guard lock(mutex_);
        publishRate(key, change);
        return TaskNameResult::changed;
    }

    auto TransferTaskRepository::renameTask(std::int64_t owner, TaskNameChange change,
                                            std::int64_t now) -> TaskNameResult
    {
        std::lock_guard database_lock(database_->mutex_);
        const Key key{owner, change.id_};
        {
            std::lock_guard lock(mutex_);
            const auto result = planName(key, change, now);
            if (result != TaskNameResult::changed)
                return result;
        }

        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement q(
            db, change.expected_version_
                    ? "UPDATE transfer_task_names SET display_name=?,name_version=name_version+1 "
                      "WHERE sequence=? AND name_version=?"
                    : "INSERT INTO transfer_task_names(display_name,sequence,name_version) "
                      "VALUES(?,?,1) ON CONFLICT(sequence) DO NOTHING");
        q.bind(1, change.name_);
        q.bind(2, change.sequence_);
        if (change.expected_version_)
            q.bind(3, static_cast<std::int64_t>(change.expected_version_));
        if (q.exec() != 1)
            return TaskNameResult::conflict;
        tx.commit();
        std::lock_guard lock(mutex_);
        publishName(key, change);
        return TaskNameResult::changed;
    }

    auto TransferTaskRepository::setVisibility(std::int64_t owner,
                                               const TaskVisibilityChanges& changes, bool hidden,
                                               std::int64_t now) -> TaskVisibilityResults
    {
        // All writers lock database_ first. Readers keep using the committed index during I/O.
        std::lock_guard database_lock(database_->mutex_);
        TaskVisibilityResults results;
        {
            std::lock_guard lock(mutex_);
            results = planVisibility(owner, changes, hidden, now);
        }
        if (std::ranges::find(results, TaskVisibilityResult::changed) == results.end())
            return results;

        auto& db = database_->db_;
        SQLite::Transaction tx(db);
        SQLite::Statement change(db, hidden ? "INSERT INTO transfer_task_hidden(sequence) VALUES(?)"
                                            : "DELETE FROM transfer_task_hidden WHERE sequence=?");
        for (std::size_t i = 0; i < changes.size(); ++i)
        {
            if (results[i] != TaskVisibilityResult::changed)
                continue;
            change.bind(1, changes[i].sequence_);
            if (change.exec() != 1)
                throw std::runtime_error("Inconsistent task visibility");
            change.reset();
        }
        tx.commit();
        std::lock_guard lock(mutex_);
        publishVisibility(owner, changes, results, hidden);
        return results;
    }

    void TransferTaskRepository::purge(std::int64_t now)
    {
        std::lock_guard database_lock(database_->mutex_);
        auto& db = database_->db_;
        clean(db, now);
        std::lock_guard lock(mutex_);
        expire(now);
    }
} // namespace netdisk::repository::sqlite
