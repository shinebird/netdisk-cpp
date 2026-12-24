#include "netdisk-cpp/repository/sqlite/ArchiveResumeRepository.hpp"

namespace netdisk::repository::sqlite
{
    namespace
    {
        void bindKey(SQLite::Statement& s, const ResumeKey& k)
        {
            s.bind(1, k.owner_);
            s.bind(2, k.id_);
            s.bind(3, k.role_);
        }
        auto readRow(SQLite::Statement& s) -> ArchiveResumeRecord
        {
            ArchiveResumeRecord r;
            r.key_ = {s.getColumn(0).getInt64(), s.getColumn(1).getString(),
                      s.getColumn(2).getString()};
            int i = 3;
            for (auto n :
                 {&r.revision_, &r.generation_, &r.expires_, &r.files_, &r.bytes_, &r.reserved_})
                *n = s.getColumn(i++).getInt64();
            for (auto v : {&r.state_, &r.manifest_, &r.root_, &r.recipe_, &r.receipt_, &r.attempt_})
                *v = s.getColumn(i++).getString();
            return r;
        }
    } // namespace
    ArchiveResumeRepository::ArchiveResumeRepository(std::shared_ptr<UploadDatabase> server)
        : shared_(std::move(server)), mutex_(shared_->mutex_), db_(shared_->db_)
    {
        initialize();
    }
    ArchiveResumeRepository::ArchiveResumeRepository(const std::filesystem::path& file)
        : local_(std::make_unique<SQLite::Database>(
              reinterpret_cast<const char*>(file.u8string().c_str()),
              SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE)),
          mutex_(guard_), db_(*local_)
    {
        db_.exec("PRAGMA busy_timeout=5000; PRAGMA foreign_keys=ON; PRAGMA journal_mode=WAL; "
                 "PRAGMA synchronous=FULL;");
        initialize();
    }
    void ArchiveResumeRepository::initialize()
    {
        std::lock_guard lock(mutex_);
        db_.exec(R"sql(
CREATE TABLE IF NOT EXISTS archive_resume_sessions(
 owner INTEGER,id TEXT,role TEXT,revision INTEGER,generation INTEGER,expires INTEGER,
 files INTEGER,bytes INTEGER,reserved INTEGER,state TEXT,manifest BLOB,root TEXT,recipe TEXT,receipt TEXT,attempt TEXT,
 PRIMARY KEY(owner,id,role));
CREATE TABLE IF NOT EXISTS archive_resume_members(
 owner INTEGER,id TEXT,role TEXT,name TEXT,stage TEXT,identity BLOB,digest BLOB,parent BLOB,size INTEGER,
 PRIMARY KEY(owner,id,role,name),
 FOREIGN KEY(owner,id,role) REFERENCES archive_resume_sessions ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS archive_resume_attempts(
 owner INTEGER,id TEXT,role TEXT,generation INTEGER,attempt TEXT,receipt TEXT,state TEXT,files INTEGER,bytes INTEGER,updated INTEGER,
 PRIMARY KEY(owner,id,role,generation),
 FOREIGN KEY(owner,id,role) REFERENCES archive_resume_sessions ON DELETE CASCADE);
)sql");
    }
    auto ArchiveResumeRepository::find(const ResumeKey& k) -> std::optional<ArchiveResumeRecord>
    {
        std::lock_guard lock(mutex_);
        SQLite::Statement s(
            db_, "SELECT * FROM archive_resume_sessions WHERE owner=? AND id=? AND role=?");
        bindKey(s, k);
        if (s.executeStep())
            return readRow(s);
        return {};
    }
    auto ArchiveResumeRepository::rows() -> ResumeRows
    {
        ResumeRows r;
        SQLite::Statement s(db_, "SELECT * FROM archive_resume_sessions");
        while (s.executeStep())
            r.push_back(readRow(s));
        return r;
    }
    auto ArchiveResumeRepository::list() -> ResumeRows
    {
        std::lock_guard lock(mutex_);
        return rows();
    }
    auto ArchiveResumeRepository::members(const ResumeKey& k) -> Checkpoints
    {
        std::lock_guard lock(mutex_);
        Checkpoints r;
        SQLite::Statement s(
            db_, "SELECT name,stage,identity,digest,parent,size FROM archive_resume_members WHERE "
                 "owner=? AND id=? AND role=? ORDER BY name");
        bindKey(s, k);
        while (s.executeStep())
            r.push_back({s.getColumn(0).getString(), s.getColumn(1).getString(),
                         s.getColumn(2).getString(), s.getColumn(3).getString(),
                         s.getColumn(4).getString(), s.getColumn(5).getInt64()});
        return r;
    }
    void ArchiveResumeRepository::save(ArchiveResumeRecord& r,
                                       std::span<const ArchiveCheckpoint> batch, bool reset)
    {
        std::lock_guard lock(mutex_);
        SQLite::Transaction transaction(db_);
        SQLite::Statement check(db_, "SELECT revision,reserved FROM archive_resume_sessions WHERE "
                                     "owner=? AND id=? AND role=?");
        bindKey(check, r.key_);
        bool found = check.executeStep();
        if ((found ? check.getColumn(0).getInt64() : 0) != r.revision_)
            throw std::runtime_error("RESUME_BUSY");
        if (!found || check.getColumn(1).getInt64() < r.reserved_)
            checkReservation(r, rows());
        check.reset();
        SQLite::Statement s(
            db_, found
                     ? "UPDATE archive_resume_sessions SET "
                       "revision=?4,generation=?5,expires=?6,files=?7,bytes=?8,reserved=?9,state=?"
                       "10,manifest=?11,root=?12,recipe=?13,receipt=?14,attempt=?15 WHERE owner=?1 "
                       "AND id=?2 AND role=?3"
                     : "INSERT INTO archive_resume_sessions VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        bindKey(s, r.key_);
        s.bind(4, r.revision_ + 1);
        s.bind(5, r.generation_);
        s.bind(6, r.expires_);
        s.bind(7, r.files_);
        s.bind(8, r.bytes_);
        s.bind(9, r.reserved_);
        s.bind(10, r.state_);
        s.bind(11, r.manifest_);
        s.bind(12, r.root_);
        s.bind(13, r.recipe_);
        s.bind(14, r.receipt_);
        s.bind(15, r.attempt_);
        s.exec();
        if (reset)
        {
            SQLite::Statement del(
                db_, "DELETE FROM archive_resume_members WHERE owner=? AND id=? AND role=?");
            bindKey(del, r.key_);
            del.exec();
        }
        if (!batch.empty())
        {
            SQLite::Statement m(
                db_, "INSERT OR REPLACE INTO archive_resume_members VALUES(?,?,?,?,?,?,?,?,?)");
            for (auto& f : batch)
            {
                bindKey(m, r.key_);
                m.bind(4, f.name_);
                m.bind(5, f.stage_);
                m.bind(6, f.identity_);
                m.bind(7, f.digest_);
                m.bind(8, f.parent_);
                m.bind(9, f.size_);
                m.exec();
                m.reset();
            }
        }
        SQLite::Statement a(
            db_, "INSERT OR REPLACE INTO archive_resume_attempts VALUES(?,?,?,?,?,?,?,?,?,?)");
        bindKey(a, r.key_);
        a.bind(4, r.generation_);
        a.bind(5, r.attempt_);
        a.bind(6, r.receipt_);
        a.bind(7, r.state_);
        a.bind(8, r.files_);
        a.bind(9, r.bytes_);
        a.bind(10, r.expires_);
        a.exec();
        transaction.commit();
        ++r.revision_;
    }
    void ArchiveResumeRepository::erase(const ArchiveResumeRecord& r)
    {
        std::lock_guard lock(mutex_);
        SQLite::Statement s(
            db_,
            "DELETE FROM archive_resume_sessions WHERE owner=? AND id=? AND role=? AND revision=?");
        bindKey(s, r.key_);
        s.bind(4, r.revision_);
        if (s.exec() != 1)
            throw std::runtime_error("RESUME_BUSY");
    }
} // namespace netdisk::repository::sqlite
