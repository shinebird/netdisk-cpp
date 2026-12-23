#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"
#include "netdisk-cpp/service/generic/transfer/ContentPreflight.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"

#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"

#include <algorithm>
#include <atomic>

#include <openssl/rand.h>

namespace netdisk::service::transfer
{
    namespace archive = utils::compression;
    namespace work = core::work;
    namespace cobalt = boost::cobalt;
    namespace fs = std::filesystem;
    namespace
    {
        std::atomic_size_t retained{};
        constexpr auto lease = std::chrono::seconds(120);
        void require(bool ok)
        {
            if (!ok)
                throw std::invalid_argument("INVALID_INCREMENTAL_PLAN");
        }
        auto nonce() -> std::string
        {
            std::string key(16, 0);
            if (RAND_bytes(reinterpret_cast<unsigned char*>(key.data()), 16) != 1)
                throw std::runtime_error("Cannot create incremental key");
            return key;
        }
        void validateBatch(const Manifest& m)
        {
            require(!m.empty() && m.size() <= manifest_batch);
            std::size_t bytes = 512;
            for (auto& e : m)
            {
                bytes += 128 + 6 * e.name_.size();
                require(bytes <= manifest_bytes && e.target_.empty() && !e.name_.empty() &&
                        ((e.kind_ == "DIRECTORY" && !e.size_) || e.kind_ == "REGULAR"));
            }
        }
        void checked(const PreflightReport& report)
        {
            if (!report.errors_ && !report.incomplete_)
                return;
            for (auto& i : report.issues_)
                if (i.severity_ == "ERROR")
                {
                    if (i.code_ == "DESTINATION_SIZE_MISMATCH")
                        throw archive::ComparisonFailure("DESTINATION_CONTENT_MISMATCH");
                    if (archive::comparisonError(i.code_))
                        throw archive::ComparisonFailure(i.code_.c_str());
                    throw std::runtime_error(i.code_);
                }
            throw std::runtime_error("INCREMENTAL_SCAN_FAILED");
        }
    } // namespace
    void IncrementalPlan::feed(std::string_view value)
    {
        chain_.add(std::to_string(value.size()));
        chain_.add(":");
        chain_.add(value);
    }
    IncrementalPlan::IncrementalPlan(const IncrementalFrame& f)
    {
        require(archive::supportsIncremental(f.method_) && f.codec_.empty());
        target_ = {f.directory_, f.method_,
                   f.codec_,     f.level_,
                   {},           archive::comparisonPolicy(f.policy_),
                   false,        PreflightMode::content};
        source_ = {f.paths_, f.method_, f.codec_, f.level_, f.base_};
        if (f.phase_ == "pull")
        {
            require(f.directory_.empty() && f.paths_.size() <= archive_tree_selections &&
                    selectArchive(source_).has_value());
            scan_ = std::make_unique<PreflightScan>(source_, &session_, true, true);
            next_ = "next";
        }
        else
        {
            require(f.phase_ == "push" && f.paths_.empty() && !f.base_ &&
                    !f.directory_.contains(char(0)) && localPath(f.directory_).is_absolute() &&
                    selectArchive({{"entry"}, f.method_, f.codec_, f.level_}).has_value());
            next_ = "probe";
        }
        require(!f.hasPage() && (f.version_ == 1 || f.version_ == 2));
        if (f.version_ == 2)
        {
            require(target_.conflict_ == archive::ArchiveConflictPolicy::overwrite_if_different);
            stats_.delta_.emplace();
        }
        feed(f.version_ == 2 ? "netdisk-archive-incremental-v2:rollsum32:sha256"
                             : "netdisk-archive-incremental-v1");
        feed(f.method_);
        feed(f.codec_);
        feed(f.level_ ? std::to_string(*f.level_) : "");
        feed(f.policy_);
        if (!f.resume_id_.empty())
        {
            validateResumeId(f.resume_id_);
            resume_id_ = f.resume_id_;
            resume_policy_ = f.resume_policy_;
            require(resume_policy_ == "error" || resume_policy_ == "compare" ||
                    resume_policy_ == "overwrite");
            feed("archive-resume-v1");
            feed(resume_id_);
            feed(resume_policy_);
        }
    }
    IncrementalPlan::~IncrementalPlan() { retained -= budget_; }
    void IncrementalPlan::charge(std::size_t cost)
    {
        // Reserve scratch space once per v2 plan for signatures, the lookup index and paged
        // instructions.
        if (!budget_ && stats_.delta_)
            cost += 16UZ * 1024 * 1024;
        budget_ += cost;
        if (retained.fetch_add(cost) + cost > 256UZ * 1024 * 1024 || budget_ > 64UZ * 1024 * 1024)
            throw archive::ArchiveLimit("Incremental plan limit");
    }
    void IncrementalPlan::append(std::string_view actions)
    {
        require(actions.size() == batch_.entries_.size() &&
                actions.size() <= 100000 - entries_.size());
        std::size_t i{};
        for (auto& e : batch_.entries_)
        {
            const char a = actions[i++];
            const auto path = localPath(e.name_);
            const auto cost =
                512 + 4 * e.name_.size() +
                (e.local_ ? e.local_->path_.native().size() * sizeof(fs::path::value_type) +
                                e.local_->version_.size()
                          : 0);
            charge(cost);
            const bool directory = e.kind_ == "DIRECTORY";
            require(names_.emplace(path, directory).second);
            if (directory)
                require(a == 'D');
            else
            {
                require((a == 'C' && e.digest_.empty()) ||
                        ((a == 'S' || (a == 'H' && !resume_id_.empty())) &&
                         (!e.size_ || !e.digest_.empty())) ||
                        (a == 'R' && target_.conflict_ ==
                                         archive::ArchiveConflictPolicy::overwrite_if_different));
                auto& s = stats_;
                require(e.size_ <= (1ULL << 40) - s.selected_.bytes_);
                ++s.selected_.files_;
                s.selected_.bytes_ += e.size_;
                if (a == 'H')
                {
                    ++held_files_;
                    held_bytes_ += e.size_;
                }
                auto& group = (a == 'H' || a == 'S') ? s.reused_ : s.transferred_;
                ++group.files_;
                group.bytes_ += e.size_;
                if (!e.digest_.empty())
                {
                    s.source_read_ += e.size_;
                    s.destination_read_ += e.size_;
                }
            }
            e.action_ = a;
            feed(e.name_);
            feed(e.kind_);
            feed(std::to_string(e.size_));
            feed(actions.substr(i - 1, 1));
            feed(e.digest_);
            entries_.push_back(std::move(e));
        }
        batch_ = {};
    }
    auto IncrementalPlan::advance(work::WorkManager& workers, const IncrementalFrame& f,
                                  std::stop_token stop) -> cobalt::task<IncrementalFrame>
    {
        require(f.version_ == (stats_.delta_ ? 2U : 1U));
        if (stats_.delta_ && (f.phase_ == "delta-probe" || f.phase_ == "signature" ||
                              f.phase_ == "delta-plan" || f.phase_ == "delta-confirm"))
        {
            require(f.entries_.empty() && f.indexes_.empty() && f.digests_.empty() &&
                    f.decisions_.empty());
            auto job = [&] { return advanceDelta(f, stop); };
            co_return co_await work::run(workers, work::WorkKind::file, job, stop);
        }
        require(!f.hasPage() && next_ == f.phase_ && !next_.empty());
        require((f.phase_ == "probe" || f.entries_.empty()) &&
                (f.phase_ == "hash" || f.indexes_.empty()) &&
                (f.phase_ == "compare" || f.digests_.empty()) &&
                (f.phase_ == "decide" || f.decisions_.empty()));
        IncrementalFrame reply;
        reply.phase_ = f.phase_;
        if (next_ == "next")
        {
            for (;;)
            {
                auto step = [&] { return scan_->next(stop); };
                auto b = co_await work::run(workers, work::WorkKind::file, step, stop);
                if (b.summary_)
                {
                    checked(*b.summary_);
                    require(!b.summary_->skipped_);
                    next_ = "done";
                    reply.phase_ = "done";
                    break;
                }
                if (b.entries_.empty())
                    continue;
                validateBatch(b.entries_);
                batch_.entries_ = std::move(b.entries_);
                if (!resume_id_.empty())
                {
                    utils::Sha256 hash;
                    auto add = [&](std::string_view value)
                    {
                        hash.add(std::to_string(value.size()));
                        hash.add(":");
                        hash.add(value);
                    };
                    for (auto& e : batch_.entries_)
                    {
                        add(e.name_);
                        add(pathText(e.local_.value().path_));
                        add(e.kind_ == "DIRECTORY" ? "" : e.local_->version_);
                    }
                    reply.resume_tag_ = hash.digest();
                    feed(reply.resume_tag_);
                }

                for (auto& e : batch_.entries_)
                    reply.entries_.push_back({e.name_, e.kind_, {}, e.size_});
                next_ = "hash";
                break;
            }
        }
        else if (next_ == "probe")
        {
            validateBatch(f.entries_);
            auto step = [&]
            {
                auto report =
                    inspectDestination(target_, f.entries_, false, stop, &batch_.entries_, true);
                if (recovery_ && !report.errors_)
                {
                    if (resume_policy_ == "error")
                        for (auto& e : batch_.entries_)
                            if (e.kind_ == "REGULAR" && e.local_)
                                throw archive::ComparisonFailure("DESTINATION_CHANGED");
                    recovery_->probe(batch_.entries_, f.resume_tag_, stop);
                    feed(f.resume_tag_);
                }
                return report;
            };
            batch_.report_ = co_await work::run(workers, work::WorkKind::file, step, stop);
            checked(batch_.report_);
            reply.indexes_ = batch_.report_.candidates_;
            if (recovery_)
                recovery_->candidates(batch_.entries_, reply.indexes_);
            next_ = "compare";
        }
        else if (next_ == "hash")
        {
            reply.digests_ =
                co_await hashCandidates(workers, batch_.entries_, f.indexes_, session_, stop);
            for (auto& d : reply.digests_)
            {
                if (!d.error_.empty())
                    throw std::runtime_error(d.error_);
                batch_.entries_[d.index_].digest_ = d.hash_;
            }
            next_ = "decide";
        }
        else if (next_ == "compare")
        {

            if (recovery_)
            {
                Digests regular;
                auto all = batch_.report_.candidates_;
                recovery_->candidates(batch_.entries_, all);
                require(all.size() == f.digests_.size());
                for (std::size_t i = 0; i < all.size(); ++i)
                {
                    auto& d = f.digests_[i];
                    require(d.index_ == all[i]);
                    if (std::ranges::binary_search(batch_.report_.candidates_, d.index_))
                        regular.push_back(d);
                }
                co_await compareContent(workers, batch_, regular, session_, stop);
                recovery_->decide(batch_.entries_, f.digests_);
            }
            else
                co_await compareContent(workers, batch_, f.digests_, session_, stop);
            checked(batch_.report_);
            require(batch_.report_.content_->complete_);
            for (auto& e : batch_.entries_)
                reply.decisions_ += e.action_;
            append(reply.decisions_);
            next_ = "probe";
        }
        else
        {
            require(next_ == "decide");
            append(f.decisions_);
            next_ = "next";
        }
        co_return reply;
    }
    void IncrementalPlan::seal()
    {
        require(next_ == (stats_.delta_ ? "confirmed"
                          : source()    ? "done"
                                        : "probe") &&
                !entries_.empty());
        for (auto& [name, dir] : names_)
        {
            for (auto parent = name.parent_path(); !parent.empty(); parent = parent.parent_path())
            {
                auto it = names_.find(parent);
                require(it == names_.end() || it->second);
            }
        }
        next_.clear();
        key_.digest_ = stats_.plan_digest_ = chain_.digest();
        require(stats_.valid());
        if (recovery_)
            recovery_->seal(stats_.transferred_.bytes_);
    }
    auto IncrementalPlan::estimate(std::stop_token stop) const -> PreflightReport
    {
        PreflightReport report;
        report.retained_files_ = held_files_;
        report.retained_bytes_ = held_bytes_;
        DeltaEstimate e;
        StoragePlanner volumes;
        const auto root = localPath(target_.directory_);
        if (!source())
            volumes.stage(root, 0, 0, false);
        for (const auto& item : entries_)
        {
            if (stop.stop_requested())
                throw work::WorkException(work::WorkError::cancelled);
            if (item.action_ == 'D')
            {
                ++report.directories_;
                continue;
            }
            if (item.local_)
            {
                const auto& local = *item.local_;
                if (archive::contentVersion(
                        local.path_, source() ? item.size_ : item.existing_size_) != local.version_)
                    throw archive::ComparisonFailure(source() ? "SOURCE_CHANGED"
                                                              : "DESTINATION_CHANGED");
            }
            else if (!source() && fs::exists(fs::symlink_status(root / localPath(item.name_))))
                throw archive::ComparisonFailure("DESTINATION_CHANGED");
            if (source() || item.action_ == 'S' || item.action_ == 'H')
                continue;
            auto old = item.existing_size_;
            bool reclaim = false;
            if (old && item.local_)
            {
                std::error_code ec;
                reclaim = fs::hard_link_count(item.local_->path_, ec) == 1 && !ec;
                if (!reclaim)
                    report.issue(IssueOrigin::destination, "RECLAIM_UNCERTAIN", item.name_, true);
            }
            volumes.stage((root / localPath(item.name_)).parent_path(), item.size_, old, reclaim);
            if (item.action_ != 'P')
            {
                ++e.full_transfer_files_;
                accumulate(e.full_transfer_bytes_, item.size_);
                if (stats_.delta_)
                {
                    const auto code = item.action_ == 'C'                   ? "MISSING_BASIS"
                                      : item.size_ < utils::delta::min_size ? "SOURCE_TOO_SMALL"
                                      : item.size_ > utils::delta::max_size ? "SOURCE_TOO_LARGE"
                                      : old < utils::delta::min_size        ? "BASIS_TOO_SMALL"
                                      : old > utils::delta::max_size        ? "BASIS_TOO_LARGE"
                                                                            : "MATCH_FALLBACK";
                    ++e.reasons_[code];
                }
            }
        }
        if (source())
            return report;
        volumes.finish(e);
        e.logical_bytes_ = stats_.selected_.bytes_;
        e.reused_file_bytes_ = stats_.reused_.bytes_;
        e.reused_files_ = stats_.reused_.files_;
        e.source_read_bytes_ = stats_.source_read_;
        e.destination_read_bytes_ = stats_.destination_read_;
        if (stats_.delta_)
        {
            const auto& d = *stats_.delta_;
            e.block_ = true;
            e.reused_blocks_ = d.reused_blocks_;
            e.reused_block_bytes_ = d.reused_bytes_;
            e.patched_files_ = d.patched_files_;
            e.literal_bytes_ = d.literal_bytes_;
            e.signature_bytes_ = d.signature_bytes_;
            e.instruction_bytes_ = d.instruction_bytes_;
            e.fallback_files_ = d.fallback_files_;
        }
        report.delta_ = std::move(e);
        finishEstimate(report);
        return report;
    }
    auto IncrementalPlan::sending() const -> std::expected<ArchivePlan, ArchiveError>
    {
        require(source() && stats_.valid());
        auto plan = selectArchive(source_);
        if (!plan)
            return plan;
        plan->plan_digest_ = key_.digest_;
        plan->relative_ = source_.base_path_.has_value();
        for (auto& e : entries_)
        {
            auto& file = e.local_.value();
            plan->inputs_.push_back({file.path_,
                                     localPath(e.name_),
                                     archive::ArchiveLayout::relative,
                                     file.version_,
                                     e.action_ == 'D' ? archive::ArchiveMember::directory
                                                      : archive::ArchiveMember::regular,
                                     {},
                                     e.size_,
                                     true,
                                     e.action_ == 'S' || e.action_ == 'H'});
            if (e.action_ == 'P')
                plan->inputs_.back().delta_ = patches_.at(plan->inputs_.size() - 1);
        }
        return plan;
    }
    void IncrementalPlan::skipReused()
    {
        while (cursor_ < entries_.size() &&
               (entries_[cursor_].action_ == 'S' || entries_[cursor_].action_ == 'H'))
            ++cursor_;
    }
    void IncrementalPlan::verifyFile()
    {
        if (file_ && file_->digest() != expected_)
            throw archive::InvalidArchive("Incremental member digest mismatch");
        file_.reset();
    }
    void IncrementalPlan::bind(archive::ExtractionProgress& progress)
    {
        require(!source() && stats_.valid());
        progress.entry_ = [this](const fs::path& path, bool directory, std::int64_t size)
        {
            verifyFile();
            skipReused();
            if (cursor_ == entries_.size())
                throw archive::InvalidArchive("Unexpected incremental member");
            auto& e = entries_[cursor_++];
            // Tar encodes directories with a trailing separator. A regular member must
            // still match the exact normalized name.
            const auto& name = directory && !path.has_filename() ? path.parent_path() : path;
            if (localPath(e.name_) != name || (e.action_ == 'D') != directory || size < 0 ||
                std::uint64_t(size) !=
                    (e.action_ == 'P' ? patches_.at(cursor_ - 1)->literal_ : e.size_))
                throw archive::InvalidArchive("Incremental member mismatch");
            if (e.action_ == 'P')
            {
                const auto& local = e.local_.value();
                if (archive::contentVersion(local.path_, e.existing_size_) != local.version_)
                    throw archive::ComparisonFailure("DESTINATION_CHANGED");
            }
            else if (!e.digest_.empty())
            {
                expected_ = e.digest_;
                file_.emplace();
            }
        };
        if (!patches_.empty())
            progress.delta_ = [this]() -> const utils::delta::DeltaPlan*
            {
                auto it = patches_.find(cursor_ - 1);
                return it == patches_.end() ? nullptr : it->second.get();
            };
        progress.payload_ = [this](std::string_view b)
        {
            if (file_)
                file_->add(b);
        };
    }
    void IncrementalPlan::verify(std::stop_token stop)
    {
        verifyFile();
        skipReused();
        if (cursor_ != entries_.size())
            throw archive::InvalidArchive("Incomplete incremental archive");
        for (auto& e : entries_)
        {
            if (stop.stop_requested())
                throw work::WorkException(work::WorkError::cancelled);
            if (e.action_ == 'D')
                continue;
            try
            {
                if (e.local_)
                {
                    auto& local = *e.local_;
                    if (archive::contentVersion(local.path_, e.existing_size_) != local.version_)
                        throw archive::ContentChanged();
                }
                else if (fs::symlink_status(localPath(target_.directory_) / localPath(e.name_))
                             .type() != fs::file_type::not_found)
                    throw archive::ContentChanged();
            }
            catch (...)
            {
                throw archive::ComparisonFailure("DESTINATION_CHANGED");
            }
        }
    }

    struct IncrementalRegistry::State
    {
            std::int64_t owner_;
            unsigned version_;
            PreflightPermit permit_;
            std::shared_ptr<IncrementalPlan> plan_;
            std::stop_source stop_;
            std::chrono::steady_clock::time_point expires_{std::chrono::steady_clock::now() +
                                                           lease};
            std::uint64_t sequence_{};
            bool busy_{}, sealed_{};
            PlanPurpose purpose_ = PlanPurpose::transfer;
            State(PreflightBudget& budget, std::int64_t owner, const IncrementalFrame& f)
                : owner_(owner), version_(f.version_),
                  permit_(budget, f.phase_ == "pull" ? std::optional(owner) : std::nullopt),
                  plan_(std::make_shared<IncrementalPlan>(f))
            {
            }
    };
    void IncrementalRegistry::purge()
    {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(plans_,
                      [&](const auto& e) { return !e.second->busy_ && e.second->expires_ <= now; });
    }
    void IncrementalRegistry::drain()
    {
        std::lock_guard lock(mutex_);
        draining_ = true;
        for (auto& [id, s] : plans_)
            s->stop_.request_stop();
        plans_.clear();
    }
    auto IncrementalRegistry::exchange(work::WorkManager& workers, std::int64_t owner,
                                       std::string_view action, const IncrementalFrame& f,
                                       std::stop_token parent) -> cobalt::task<IncrementalFrame>
    {
        IncrementalFrame reply;
        reply.version_ = f.version_;
        require(!f.estimate_);
        const bool resume = action.starts_with("resume/");
        const bool prepare = action == "resume/prepare" ||
                             (action == "resume/preflight" && f.resume_state_ == "PAUSED");
        if (resume)
        {
            require(resume_enabled_);
            validateResumeId(f.resume_id_);
            if (action == "resume/open" || action == "resume/prepare" ||
                action == "resume/preflight")
            {
                require(f.phase_ == "pull" || allow_receive_);
                action = action == "resume/preflight" ? "preflight/open" : "open";
                reply.resume_id_ = f.resume_id_;
            }
            else
            {
                require(allow_receive_);

                if (action == "resume/pause")
                {
                    std::shared_ptr<ResumeSession> session;
                    {
                        std::lock_guard lock(mutex_);
                        auto it = receivers_.find({owner, f.resume_id_, "receiver"});
                        if (it != receivers_.end())
                            session = it->second.lock();
                    }
                    if (session)
                    {
                        session->pause_.request_stop();
                        reply.resume_id_ = f.resume_id_;
                        reply.resume_state_ = "PAUSING";
                        reply.phase_ = "resume";
                        co_return reply;
                    }
                }
                auto job = [&] { return resumeControl(store_, owner, action, f); };
                co_return co_await work::run(workers, work::WorkKind::file, job, parent);
            }
        }
        else
            require(f.resume_id_.empty());

        require(action == "step" || !f.hasPage());
        std::shared_ptr<State> s;
        {
            std::lock_guard lock(mutex_);
            purge();
            require(!draining_ && !parent.stop_requested());
            if (action == "open" || action == "preflight/open")
            {
                require(f.id_.empty() && !f.sequence_ && f.entries_.empty() && f.indexes_.empty() &&
                        f.digests_.empty() && f.decisions_.empty() && f.digest_.empty() &&
                        f.ticket_.empty());
                s = std::make_shared<State>(budget_, owner, f);
                if (resume && !s->plan_->source())
                    s->plan_->recovery_ =
                        std::make_shared<ResumeSession>(store_, owner, f, prepare);
                if (action == "preflight/open")
                    s->purpose_ = PlanPurpose::preflight;
                reply.id_ = nonce();
                reply.phase_ = f.phase_;
                require(plans_.emplace(reply.id_, s).second);
                co_return reply;
            }
            auto it = plans_.find(f.id_);
            require(it != plans_.end() && it->second->owner_ == owner);
            s = it->second;
            require(f.version_ == s->version_);
            reply.id_ = f.id_;
            reply.sequence_ = s->sequence_;
            if (action == "cancel")
            {
                s->stop_.request_stop();
                plans_.erase(it);
                reply.phase_ = "cancelled";
                co_return reply;
            }
            if (action == "status")
            {
                reply.phase_ = s->sealed_ ? "sealed" : s->busy_ ? "busy" : "ready";
                s->expires_ = std::chrono::steady_clock::now() + lease;
                co_return reply;
            }
            require(!s->busy_ && !s->sealed_ && f.sequence_ == s->sequence_ + 1 &&
                    f.directory_.empty() && f.paths_.empty() && f.policy_.empty() &&
                    f.method_.empty() && f.codec_.empty() && !f.level_ && !f.base_ &&
                    f.ticket_.empty());
            s->busy_ = true;
        }
        std::stop_callback cancel(parent, [&] { s->stop_.request_stop(); });
        try
        {
            if (action == "seal" || action == "preflight/finish")
            {
                const bool inspect = s->purpose_ == PlanPurpose::preflight;
                require(inspect == (action == "preflight/finish"));
                require(f.phase_ == (inspect ? "estimate" : "seal") && f.digest_.size() == 32 &&
                        f.entries_.empty() && f.indexes_.empty() && f.digests_.empty() &&
                        f.decisions_.empty());
                auto job = [&]
                {
                    s->plan_->seal();
                    if (inspect)
                    {
                        auto report = s->plan_->estimate(s->stop_.get_token());
                        if (!s->plan_->source())
                            reply.estimate_ = std::make_shared<PreflightReport>(std::move(report));
                    }
                };
                co_await work::run(workers, work::WorkKind::file, job, s->stop_.get_token());
                require(f.digest_ == s->plan_->stats_.plan_digest_);
                reply.phase_ = inspect ? "estimated" : "sealed";
                reply.digest_ = f.digest_;
                if (!inspect)
                {
                    reply.ticket_ = nonce();
                    s->plan_->key_ = {f.id_, reply.ticket_, f.digest_};
                }
            }
            else
            {
                require(action == "step" && f.digest_.empty());
                reply = co_await s->plan_->advance(workers, f, s->stop_.get_token());
            }
            std::lock_guard lock(mutex_);
            require(!s->stop_.stop_requested());
            s->expires_ = std::chrono::steady_clock::now() + lease;
            s->busy_ = false;
            s->sealed_ = action == "seal";
            if (action == "preflight/finish")
                plans_.erase(f.id_);
            reply.version_ = f.version_;
            reply.id_ = f.id_;
            reply.sequence_ = ++s->sequence_;
        }
        catch (const archive::ComparisonFailure& e)
        {
            std::lock_guard lock(mutex_);
            plans_.erase(f.id_);
            reply.id_ = f.id_;
            reply.sequence_ = f.sequence_;
            reply.error_ = e.what();
            co_return reply;
        }
        catch (...)
        {
            std::lock_guard lock(mutex_);
            plans_.erase(f.id_);
            throw;
        }
        co_return reply;
    }
    auto IncrementalRegistry::consume(std::int64_t owner, const IncrementalTicket& key, bool source)
        -> std::shared_ptr<IncrementalPlan>
    {
        std::lock_guard lock(mutex_);
        purge();
        auto it = plans_.find(key.id_);
        require(it != plans_.end() && it->second->owner_ == owner &&
                it->second->purpose_ == PlanPurpose::transfer && it->second->sealed_);
        auto plan = it->second->plan_;
        require(plan->source() == source && key.ticket_ == plan->key_.ticket_ &&
                key.digest_ == plan->key_.digest_);

        if (plan->recovery_)
        {
            std::erase_if(receivers_, [](const auto& p) { return p.second.expired(); });
            auto& weak = receivers_[plan->recovery_->key()];
            require(weak.expired());
            weak = plan->recovery_;
        }
        plans_.erase(it);
        return plan;
    }
} // namespace netdisk::service::transfer
