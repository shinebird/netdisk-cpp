#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <algorithm>
#include <chrono>

namespace netdisk::service::transfer
{
    namespace arc = utils::compression;
    namespace repo = repository;
    namespace
    {
        auto now() -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        }
        auto stageFile(const repo::ArchiveCheckpoint& m) -> arc::ArchiveStage
        {
            return {localPath(m.name_), localPath(m.stage_), m.identity_,
                    m.parent_,          m.digest_,           static_cast<std::uint64_t>(m.size_)};
        }

        auto member(const arc::ArchiveStage& f) -> repo::ArchiveCheckpoint
        {
            auto name = f.relative_.generic_u8string();
            return {std::string(name.begin(), name.end()),
                    pathText(f.stage_),
                    f.identity_,
                    f.digest_,
                    f.parent_,
                    static_cast<std::int64_t>(f.size_)};
        }
        void discard(const repo::ArchiveResumeStore& store, repo::ArchiveResumeRecord& r,
                     bool expired)
        {
            if (r.state_ != "PAUSED" && r.state_ != "ABORTING")
                throw std::runtime_error("RESUME_BUSY");
            r.state_ = "ABORTING";
            (*store)->save(r, {}, false);
            for (auto& f : (*store)->members(r.key_))
                arc::removeStage(localPath(r.root_), stageFile(f));
            r.state_ = expired ? "EXPIRED" : "ABORTED";
            r.expires_ = resumeExpiry();
            r.reserved_ = r.files_ = r.bytes_ = 0;
            (*store)->save(r, {}, true);
        }
        void repair(const repo::ArchiveResumeStore& store, repo::ArchiveResumeRecord& r)
        {
            if (r.state_ == "ABORTING")
            {
                discard(store, r, false);
                return;
            }
            if (r.state_ == "RECEIVING" || r.state_ == "PUBLISHING")
            {

                if (r.state_ == "RECEIVING")
                {
                    // A crash may leave files whose names and identities were journaled but whose
                    // contents have never reached a durable checkpoint. Never guess from a glob.
                    auto files = (*store)->members(r.key_);
                    const auto removed =
                        std::erase_if(files,
                                      [&](const auto& f)
                                      {
                                          if (!f.digest_.empty())
                                              return false;
                                          arc::removeStage(localPath(r.root_), stageFile(f));
                                          return true;
                                      });
                    if (removed)
                        (*store)->save(r, files, true);
                }
                r.state_ = r.state_ == "PUBLISHING" ? "IN_DOUBT" : "PAUSED";
                (*store)->save(r, {}, false);
            }
        }
        void addValue(utils::Sha256& sha, std::string_view s)
        {
            sha.add(std::to_string(s.size()));
            sha.add(":");
            sha.add(s);
        }
    } // namespace
    auto resumeExpiry() -> std::int64_t { return now() + 86400000; }
    void validateResumeId(std::string_view id)
    {
        if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string_view::npos)
            throw std::invalid_argument("INVALID_RESUME_ID");
    }
    void recoverLocal(const repo::ArchiveResumeStore& store, const repo::ResumeKey& key)
    {
        if (auto r = (*store)->find(key))
            repair(store, *r);
    }
    void IncrementalRegistry::recover()
    {
        if (!store_)
            return;
        for (auto& r : (*store_)->list())
            if (r.key_.role_ == "receiver")
            {
                try
                {
                    repair(store_, r);
                }
                catch (const std::system_error&)
                {
                    // Changed ownership or an inaccessible directory must not stop other users.
                    r.state_ = "IN_DOUBT";
                    (*store_)->save(r, {}, false);
                }
            }
        cleanup();
    }
    void IncrementalRegistry::cleanup()
    {
        if (!store_)
            return;
        for (auto& r : (*store_)->list())
        {
            if (r.expires_ > now())
                continue;
            if (r.key_.role_ == "receiver" && (r.state_ == "PAUSED" || r.state_ == "ABORTING"))
            {
                try
                {
                    discard(store_, r, true);
                }
                catch (const std::system_error&)
                {
                    r.state_ = "IN_DOUBT";
                    (*store_)->save(r, {}, false);
                }
            }
            else if (!repo::retainedSession(r))
                (*store_)->erase(r);
        }
    }
    auto resumeControl(const repo::ArchiveResumeStore& store, std::int64_t owner,
                       std::string_view action, const IncrementalFrame& f) -> IncrementalFrame
    {
        validateResumeId(f.resume_id_);
        if (!store)
            throw std::invalid_argument("ARCHIVE_RESUME_DISABLED");
        auto r = (*store)->find({owner, f.resume_id_, "receiver"});
        IncrementalFrame out;
        out.version_ = f.version_;
        out.resume_id_ = f.resume_id_;
        out.phase_ = "resume";
        if (!r)
        {
            out.resume_state_ = "NOT_FOUND";
            return out;
        }
        if (action == "resume/abort" && r->state_ != "ABORTED")
            discard(store, *r, false);
        else if (action == "resume/checkpoints")
        {
            auto entries = (*store)->members(r->key_);
            std::erase_if(entries, [](const auto& f) { return f.digest_.empty(); });
            if (f.index_ > entries.size())
                throw std::invalid_argument("INVALID_CURSOR");
            out.index_ = f.index_;
            std::size_t bytes = 0;
            while (out.index_ < entries.size() && out.entries_.size() < manifest_batch)
            {
                auto& m = entries[out.index_];
                bytes += 128 + 6 * m.name_.size();
                if (bytes > manifest_bytes)
                    break;
                out.entries_.push_back(
                    {m.name_, "REGULAR", {}, static_cast<std::uint64_t>(m.size_)});
                ++out.index_;
            }
            out.last_ = out.index_ == entries.size();
        }
        else if (action == "resume/pause")
        {
            if (r->state_ != "PAUSED")
                throw std::runtime_error("STOP_TRANSFER_FIRST");
        }
        else if (action != "resume/status" && action != "resume/abort")
            throw std::invalid_argument("INVALID_RESUME_ACTION");
        out.resume_state_ = r->state_;
        out.generation_ = r->generation_;
        out.retained_files_ = r->files_;
        out.retained_bytes_ = r->bytes_;
        out.expires_at_ms_ = r->expires_;
        out.receipt_id_ = r->receipt_;
        return out;
    }
    ResumeSession::ResumeSession(repo::ArchiveResumeStore store, std::int64_t owner,
                                 const IncrementalFrame& f, bool existing)
        : store_(std::move(store)), existing_(existing)
    {
        if (!store_)
            throw std::invalid_argument("ARCHIVE_RESUME_DISABLED");
        validateResumeId(f.resume_id_);
        record_.key_ = {owner, f.resume_id_, "receiver"};
        record_.root_ = f.directory_;
        for (auto* v : {&f.method_, &f.codec_, &f.policy_, &f.resume_policy_})
            addValue(versions_, *v);
        addValue(versions_, f.level_ ? std::to_string(*f.level_) : "");
        addValue(versions_, std::to_string(f.version_));
    }
    void ResumeSession::probe(const Manifest& entries, std::string_view tag, std::stop_token stop)
    {
        if (tag.size() != 32)
            throw std::invalid_argument("INVALID_SOURCE_TAG");
        if (!loaded_)
        {
            loaded_ = true;
            auto r = (*store_)->find(record_.key_);
            if (existing_ != r.has_value())
                throw std::runtime_error(existing_ ? "RESUME_NOT_FOUND" : "RESUME_BUSY");
            if (r)
            {
                if (r->state_ != "PAUSED" || r->expires_ < now() || r->root_ != record_.root_)
                    throw std::runtime_error("RESUME_UNAVAILABLE");
                record_ = *r;
                for (auto& f : (*store_)->members(r->key_))
                {
                    if (!f.digest_.empty() &&
                        arc::verifyStage(localPath(r->root_), stageFile(f), stop))
                    {
                        index_.emplace(f.name_, good_.size());
                        good_.push_back(std::move(f));
                    }
                    else
                        bad_.push_back(std::move(f));
                }
            }
        }
        addValue(versions_, tag);
        for (auto& e : entries)
        {
            addValue(versions_, e.name_);
            addValue(versions_, e.kind_);
            addValue(versions_, std::to_string(e.size_));
            if (e.kind_ == "REGULAR")
                addValue(versions_, e.local_ ? e.local_->version_ : "");
        }
    }
    void ResumeSession::candidates(const Manifest& entries, Indexes& indexes) const
    {
        for (std::uint32_t i = 0; i < entries.size(); ++i)
            if (entries[i].size_ && index_.contains(entries[i].name_))
                indexes.push_back(i);
        std::ranges::sort(indexes);
        indexes.erase(std::unique(indexes.begin(), indexes.end()), indexes.end());
    }
    void ResumeSession::decide(Manifest& entries, const Digests& hashes)
    {
        for (std::size_t i = 0; i < entries.size(); ++i)
        {
            auto& e = entries[i];
            auto it = index_.find(e.name_);
            if (it == index_.end())
                continue;
            auto& m = good_[it->second];
            if (e.kind_ != "REGULAR" || e.size_ != static_cast<std::uint64_t>(m.size_))
                throw arc::ComparisonFailure("SOURCE_CHANGED");
            if (e.size_)
            {
                auto d = std::ranges::find_if(hashes, [&](const auto& h) { return h.index_ == i; });
                if (d == hashes.end() || d->hash_ != m.digest_ || !d->error_.empty())
                    throw arc::ComparisonFailure("SOURCE_CHANGED");
                e.digest_ = m.digest_;
            }
            e.action_ = 'H';
            ++matched_;
        }
    }
    void ResumeSession::seal(std::uint64_t remaining)
    {
        auto digest = versions_.digest();
        if (matched_ != good_.size() || (existing_ && digest != record_.manifest_))
            throw arc::ComparisonFailure("SOURCE_CHANGED");
        record_.manifest_ = digest;
        record_.files_ = good_.size();
        record_.bytes_ = 0;
        for (auto& f : good_)
            record_.bytes_ += f.size_;
        record_.reserved_ = record_.bytes_ + remaining;
    }
    void ResumeSession::begin(Stage& stage)
    {
        record_.state_ = "RECEIVING";
        record_.receipt_ = receipt_;
        record_.expires_ = resumeExpiry();
        ++record_.generation_;
        (*store_)->save(record_, {}, false);
        active_ = true;
        last_ = std::chrono::steady_clock::now();
        for (auto& f : bad_)
            arc::removeStage(localPath(record_.root_), stageFile(f));
        if (!bad_.empty())
            (*store_)->save(record_, good_, true);

        stage.enableCheckpoints(
            [this](const arc::ArchiveStage& opened)
            {
                // Record ownership before the first payload byte. This is not a completed member.
                const auto pending = member(opened);
                (*store_)->save(record_, std::span(&pending, 1), false);
            });
    }
    void ResumeSession::flush(Stage& stage)
    {
        if (fresh_.empty())
            return;
        auto r = record_;
        r.files_ += fresh_.size();
        r.bytes_ += buffered_;
        r.expires_ = resumeExpiry();
        (*store_)->save(r, fresh_, false);
        stage.retain(fresh_.size());
        record_ = std::move(r);
        fresh_.clear();
        buffered_ = 0;
        last_ = std::chrono::steady_clock::now();
    }
    void ResumeSession::completed(Stage& stage)
    {
        auto f = stage.completedFile();
        if (!f)
            throw std::runtime_error("INVALID_CHECKPOINT");
        fresh_.push_back(member(*f));
        buffered_ += f->size_;
        if (fresh_.size() >= 64 || buffered_ >= 32ULL * 1024 * 1024 ||
            std::chrono::steady_clock::now() - last_ >= std::chrono::seconds(1))
            flush(stage);
    }
    void ResumeSession::pause(Stage& stage) noexcept
    {
        if (!active_)
            return;
        try
        {
            flush(stage);
        }
        catch (...)
        {
        }
        try
        {
            record_.state_ = "PAUSED";
            record_.expires_ = resumeExpiry();
            (*store_)->save(record_, {}, false);
        }
        catch (...)
        {
        }
        active_ = false;
    }
    auto ResumeSession::publishing(Stage& stage, std::stop_token stop) -> bool
    {
        flush(stage);
        for (auto& f : good_)
            stage.restore(stageFile(f), stop);
        if (stop.stop_requested())
            throw core::work::WorkException(core::work::WorkError::cancelled);
        record_.state_ = "PUBLISHING";
        (*store_)->save(record_, {}, false);
        active_ = false;
        return !good_.empty();
    }

    void ResumeSession::inDoubt() noexcept
    {
        if (record_.state_ != "PUBLISHING")
            return;
        try
        {
            record_.state_ = "IN_DOUBT";
            (*store_)->save(record_, {}, false);
        }
        catch (...)
        {
        }
    }
    void ResumeSession::commit()
    {
        auto r = record_;
        r.state_ = "COMMITTED";
        r.reserved_ = 0;
        r.expires_ = resumeExpiry();
        (*store_)->save(r, {}, true);
        record_ = std::move(r);
    }
} // namespace netdisk::service::transfer
