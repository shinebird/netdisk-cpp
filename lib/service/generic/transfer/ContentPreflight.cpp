#include "netdisk-cpp/service/generic/transfer/ContentPreflight.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"

#include <limits>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace cobalt = boost::cobalt;
    namespace archive = utils::compression;
    namespace
    {
        void require(bool condition)
        {
            if (!condition)
                throw std::invalid_argument("Invalid comparison batch");
        }
        auto candidateBytes(const Manifest& entries, const Indexes& selected) -> std::uint64_t
        {
            std::uint64_t bytes{};
            std::optional<std::uint32_t> last;
            for (auto i : selected)
            {
                require(i < entries.size() && (!last || i > *last));
                const auto& e = entries[i];
                require(e.kind_ == "REGULAR" && e.size_ &&
                        e.size_ <= std::numeric_limits<std::uint64_t>::max() - bytes);
                bytes += e.size_;
                last = i;
            }
            return bytes;
        }
        auto digest(work::WorkManager& workers, const ManifestEntry& e, ContentDigest& d,
                    PreflightSession& session, bool source, std::stop_token stop)
            -> cobalt::task<void>
        {
            require(e.local_.has_value());
            auto& file = *e.local_;
            utils::Sha256 hash;
            bool done = false;
            while (!done)
            {
                if (stop.stop_requested())
                    throw work::WorkException(work::WorkError::cancelled);
                auto start = d.read_;
                auto step = [&]
                {
                    try
                    {
                        if (!archive::digestStep(file.path_, file.version_, e.size_, d.read_, hash,
                                                 stop))
                            return false;
                        d.hash_ = hash.digest();
                    }
                    catch (const archive::ContentChanged&)
                    {
                        d.error_ = source ? "SOURCE_CHANGED" : "DESTINATION_CHANGED";
                    }
                    catch (const std::exception&)
                    {
                        d.error_ = source ? "SOURCE_HASH_FAILED" : "DESTINATION_COMPARE_FAILED";
                    }
                    return true;
                };
                done = co_await work::run(workers, work::WorkKind::file, step, stop);
                session.content(source ? "hashing_source" : "hashing_destination", 0, 0,
                                source ? d.read_ - start : 0, source ? 0 : d.read_ - start);
            }
        }
    } // namespace
    void checkBatch(const Manifest& entries, const PreflightReport& r, bool probe)
    {
        std::uint64_t bytes{}, files{};
        for (auto& e : entries)
            if (e.kind_ == "REGULAR")
            {
                ++files;
                require(e.size_ <= std::numeric_limits<std::uint64_t>::max() - bytes);
                bytes += e.size_;
            }
        r.validateContent(files, bytes);
        require(!r.source_ && !r.estimated_write_ &&
                (!r.candidates_.empty() == !r.batch_token_.empty()));
        if (probe)
        {
            require(r.comparison_->candidates_ == r.candidates_.size() &&
                    r.comparison_->bytes_ == candidateBytes(entries, r.candidates_) &&
                    r.content_->unresolved_.files_ >= r.candidates_.size());
        }
        else
            require(r.candidates_.empty() && (r.content_->complete_ || r.errors_));
    }
    auto hashCandidates(work::WorkManager& workers, const Manifest& entries, const Indexes& indexes,
                        PreflightSession& session, std::stop_token stop) -> cobalt::task<Digests>
    {
        session.content("selecting_candidates", indexes.size(), candidateBytes(entries, indexes));
        Digests result;
        result.reserve(indexes.size());
        for (auto i : indexes)
        {
            auto& d = result.emplace_back();
            d.index_ = i;
            co_await digest(workers, entries[i], d, session, true, stop);
        }
        co_return result;
    }
    auto compareContent(work::WorkManager& workers, ContentProbe& probe, const Digests& input,
                        PreflightSession& session, std::stop_token stop) -> cobalt::task<void>
    {
        auto& r = probe.report_;
        auto& x = *r.content_;
        require(input.size() == r.candidates_.size());
        std::size_t k{};
        for (auto& d : input)
        {
            require(d.index_ == r.candidates_[k++]);
            const auto& e = probe.entries_.at(d.index_);
            require(d.read_ <= e.size_ &&
                    (d.error_.empty() ? (d.hash_.size() == 32 && d.read_ == e.size_)
                                      : (d.hash_.empty() && (d.error_ == "SOURCE_CHANGED" ||
                                                             d.error_ == "SOURCE_HASH_FAILED"))));
        }
        for (auto& d : input)
        {
            const auto& e = probe.entries_[d.index_];
            x.source_read_ += d.read_;
            session.content("comparing_content", 0, 0, d.read_);
            if (!d.error_.empty())
            {
                r.issue(IssueOrigin::source, d.error_, e.name_);
                continue;
            }
            ContentDigest local;
            co_await digest(workers, e, local, session, false, stop);
            x.destination_read_ += local.read_;
            if (!local.error_.empty())
            {
                r.issue(IssueOrigin::destination, local.error_, e.name_);
                continue;
            }
            const bool same = local.hash_ == d.hash_;
            probe.entries_[d.index_].action_ = same ? 'S' : 'R';
            probe.entries_[d.index_].digest_ = d.hash_;
            auto& group = same ? x.identical_ : x.different_;
            ++group.files_;
            group.bytes_ += e.size_;
            --x.unresolved_.files_;
            x.unresolved_.bytes_ -= e.size_;
            if (!same)
                r.issue(IssueOrigin::destination, "DESTINATION_CONTENT_MISMATCH", e.name_,
                        r.comparison_->policy_ ==
                            archive::ArchiveConflictPolicy::overwrite_if_different);
            session.content("comparing_content", 0, 0, 0, 0, 1);
        }
        r.batch_token_.clear();
        r.candidates_.clear();
        x.complete_ = !x.unresolved_.files_;
    }
    auto destinationBatch(work::WorkManager& workers, PreflightRun& run,
                          const DestinationCheck& check, const Manifest& entries, bool restore,
                          const Digests& input) -> cobalt::task<PreflightReport>
    {
        auto probe = std::move(run.probe_);
        auto& session = run.progress();
        if (probe)
        {
            require(entries.empty());
            co_await compareContent(workers, *probe, input, session, run.token());
        }
        else
        {
            require(input.empty());
            probe = std::make_unique<ContentProbe>();
            auto step = [&]
            {
                return inspectDestination(check, entries, restore, run.token(),
                                          check.mode_ == PreflightMode::content ? &probe->entries_
                                                                                : nullptr);
            };
            probe->report_ = co_await work::run(workers, work::WorkKind::file, step, run.token());
            auto& r = probe->report_;
            if (!r.candidates_.empty())
            {
                session.content("selecting_candidates", r.candidates_.size(),
                                r.comparison_->bytes_);
                co_return run.park(std::move(probe));
            }
        }
        session.checking(probe->entries_.empty() ? entries.size() : probe->entries_.size(),
                         probe->report_);
        run.complete(probe->report_);
        co_return std::move(probe->report_);
    }
    auto ContentStream::next(work::WorkManager& workers, PreflightScan& scan, PreflightRun& run)
        -> cobalt::task<PreflightBatch>
    {
        if (!pending_.empty())
        {
            auto selected = co_await run.progress().selection();
            PreflightBatch result;
            result.token_ = std::move(token_);
            result.digests_ =
                co_await hashCandidates(workers, pending_, selected, run.progress(), run.token());
            pending_.clear();
            co_return result;
        }
        auto step = [&] { return scan.next(run.token()); };
        auto result = co_await work::run(workers, work::WorkKind::file, step, run.token());
        if (content_ && !result.entries_.empty())
        {
            pending_ = result.entries_;
            result.token_ = token_ = run.progress().offer(pending_);
        }
        co_return result;
    }
} // namespace netdisk::service::transfer
