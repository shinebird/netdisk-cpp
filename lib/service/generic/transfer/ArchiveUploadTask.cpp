#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <stdexcept>

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>

#include <openssl/rand.h>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace compression = utils::compression;
    namespace cobalt = boost::cobalt;
    namespace fs = std::filesystem;
    struct ArchiveUploadTransfer::Stats
    {
            std::mutex mutex_;
            std::string name_;
            std::uint64_t source_{}, files_{}, directories_{}, encoded_{};
            utils::Sha256 digest_;
            std::optional<compression::ArchiveLinkStats> links_;
    };
    ArchiveUploadTransfer::ArchiveUploadTransfer(const client::ClientOptions& options,
                                                 const client::ArchiveUploadRequest& request,
                                                 const work::WorkPermit& permit)
        : stats_(std::make_shared<Stats>()), permit_(permit), options_(options), request_(request)
    {
        progress("preparing");
    }
    ArchiveUploadTransfer::~ArchiveUploadTransfer() { cancel(); }
    void ArchiveUploadTransfer::cancel()
    {
        producer_.request_stop();
        if (stream_)
            stream_->cancel();
    }
    void ArchiveUploadTransfer::start(const cobalt::executor& executor,
                                      compression::TarBlockSize block)
    {
        auto state = stats_;
        compression::ExtractionProgress callbacks{
            .stop_ = producer_.get_token(),
            .update_ = [state, task = task_, file = std::shared_ptr<TransferFile>{},
                        last = std::uint64_t{}](const fs::path& path, std::int64_t length,
                                                std::uint64_t done) mutable
            {
                std::lock_guard lock(state->mutex_);
                if (!done)
                {
                    state->name_ = pathText(path);
                    last = 0;
                }
                if (task)
                {
                    if (!done)
                    {
                        file = std::make_shared<TransferFile>();
                        file->name_ = state->name_;
                        file->size_ = length;
                        file->id_ = state->files_;
                        task->file_.write(file);
                    }
                    file->written_ = done;
                    task->extra_bytes_ += done - last;
                }
                state->source_ += done - last;
                last = done;
                if (done == static_cast<std::uint64_t>(length))
                    ++state->files_;
            },
            .directory_ = [state] { ++state->directories_; },
            .encoded_ = [state](std::span<const char> bytes)
            {
                state->digest_.add({bytes.data(), bytes.size()});
                state->encoded_ += bytes.size();
            }};
        if (task_)
            callbacks.completed_ = [task = task_] { ++task->completed_; };
        if (plan_.links_)
        {
            state->links_.emplace();
            callbacks.link_ = [state](bool symbolic)
            {
                auto& links = *state->links_;
                ++(symbolic ? links.symbolic_ : links.hard_);
            };
        }
        stream_ = std::make_shared<compression::ArchiveStream>(
            std::move(plan_.inputs_), *plan_.profile_, plan_.level_, permit_, executor,
            std::move(callbacks), block);
        cancel_.emplace(options_.stop_,
                        [executor, source = producer_, weak = std::weak_ptr(stream_)]() mutable
                        {
                            source.request_stop();
                            boost::asio::post(executor,
                                              [weak]
                                              {
                                                  if (auto stream = weak.lock())
                                                      stream->cancel();
                                              });
                        });
        progress("transferring");
    }
    auto ArchiveUploadTransfer::read(std::span<char> output) -> cobalt::task<std::size_t>
    {
        if (producer_.stop_requested())
            throw std::runtime_error("Archive stopped");
        std::optional<RateGrant> grant;
        if (options_.flow_.limited())
            grant.emplace(co_await options_.flow_.acquire(output.size(), producer_.get_token()));
        auto n = co_await stream_->read(grant ? output.first(grant->size()) : output);
        if (grant)
            grant->commit(n);
        if (!n)
        {
            // ArchiveStream joins the producer's completion future before EOF.
            eof_ = true;
            freeze();
            progress("verifying");
        }
        co_return n;
    }
    void ArchiveUploadTransfer::advance(std::size_t count)
    {
        sent_ += count;
        if (task_)
            task_->total_ = sent_;
        progress("transferring");
    }
    void ArchiveUploadTransfer::progress(const std::string& phase) const
    {
        if (!options_.progress_)
            return;
        client::Progress p{phase, {}, {}, sent_, 0, 0, true, true};
        {
            std::lock_guard lock(stats_->mutex_);
            p.name_ = stats_->name_;
            p.files_ = stats_->files_;
            p.source_bytes_ = stats_->source_;
        }
        if (check_)
        {
            p.receipt_id_ = hex(check_->id_);
            if (check_->expected_)
            {
                p.archive_digest_ = hex(check_->expected_->digest_);
                p.directories_ = check_->expected_->directories_;
            }
        }
        options_.progress_(p);
    }
    auto ArchiveUploadTransfer::digest() const -> std::string
    {
        if (!eof_ || !sent_ || sent_ != stats_->encoded_ || producer_.stop_requested())
            throw std::runtime_error("Incomplete archive");
        return stats_->digest_.digest();
    }
    void validateStatus(const ArchiveStatus& r, const std::string& id)
    {
        const bool done = r.state_ == ReceiptState::committed;
        const bool partial = r.state_ == ReceiptState::partial;
        const bool ended = done || partial || r.state_ == ReceiptState::failed ||
                           r.state_ == ReceiptState::in_doubt;
        if (r.id_ != id || id.size() != 16 || r.created_ <= 0 || (r.finished_ > 0) != ended ||
            done != r.receipt_.has_value() || partial != (r.published_ != 0) ||
            (r.receipt_ && (r.receipt_->digest_.size() != 32 || !r.receipt_->archive_size_)))
            throw std::runtime_error("Inconsistent archive receipt status");
    }

    void ArchiveUploadTransfer::enableReceipts(ReceiptLookup lookup)
    {
        check_ = std::make_shared<ArchiveCheck>();
        check_->peer_ = options_;
        check_->peer_.flow_ = {};
        check_->peer_.progress_ = {};
        check_->peer_.stop_ = {};
        check_->lookup_ = lookup;
        check_->id_.resize(16);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(check_->id_.data()), 16) != 1)
            throw std::runtime_error("Cannot generate archive receipt ID");
        if (task_)
            task_->check_ = check_;
        progress("preparing");
    }
    auto ArchiveUploadTransfer::expectedReceipt() const -> ArchiveReceipt
    {
        return {sent_,
                stats_->source_,
                stats_->files_,
                stats_->directories_,
                digest(),
                stats_->links_,
                {},
                request_.links_ == compression::ArchiveLinks::copy,
                request_.conflict_,
                request_.plan_ ? std::optional(request_.plan_->stats_) : std::nullopt};
    }

    void ArchiveUploadTransfer::freeze()
    {
        if (check_)
            check_->expected_ = expectedReceipt();
    }
    auto ArchiveUploadTransfer::prepareCommit() -> cobalt::task<void>
    {
        if (task_ && task_->prepare_commit_)
        {
            const auto expected = expectedReceipt();
            co_await task_->prepare_commit_(expected);
        }
    }
    auto ArchiveCheck::query(const std::string& token, std::stop_token stop, bool retry) const
        -> cobalt::task<std::optional<ArchiveStatus>>
    {
        using namespace std::chrono_literals;
        auto ex = co_await cobalt::this_coro::executor;
        std::stop_source cancel;
        std::stop_callback parent(stop, [&] { cancel.request_stop(); });
        boost::asio::steady_timer deadline(ex, 10s);
        deadline.async_wait(
            [cancel](boost::system::error_code ec) mutable
            {
                if (!ec)
                    cancel.request_stop();
            });
        auto options = peer_;
        options.stop_ = cancel.get_token();
        for (auto delay : {0ms, 500ms, 2000ms})
        {
            if (delay.count())
            {
                if (!retry || cancel.stop_requested())
                    break;
                auto timer = std::make_shared<boost::asio::steady_timer>(ex, delay);
                std::stop_callback wake(options.stop_, [ex, timer]
                                        { boost::asio::post(ex, [timer] { timer->cancel(); }); });
                try
                {
                    co_await timer->async_wait(cobalt::use_op);
                }
                catch (const boost::system::system_error&)
                {
                    break;
                }
            }
            if (cancel.stop_requested())
                break;
            try
            {
                auto status = co_await lookup_(options, token, id_);
                if (cancel.stop_requested())
                    break;
                if (!status.finished_)
                    continue;
                // A receiver may reject an early entry before the producer reaches EOF.
                // Never accept a positive or partial receipt without the frozen manifest.
                if (status.state_ == ReceiptState::failed &&
                    compression::comparisonError(status.failure_))
                    co_return status;
                if (!expected_ || (status.receipt_ && !expected_->matches(*status.receipt_)) ||
                    status.published_ > expected_->files_)
                    break;
                co_return status;
            }
            catch (const Retryable&)
            {
                continue;
            }
            catch (const std::exception&)
            {
                break;
            }
        }
        co_return std::nullopt;
    }

    auto ArchiveUploadTransfer::recover(const std::string& token, bool committing)
        -> cobalt::task<std::optional<ArchiveReceipt>>
    {
        if (!check_ || (committing ? !check_->expected_ : !comparesExisting(request_.conflict_)) ||
            options_.stop_.stop_requested() || (task_ && (task_->published_ || task_->rejected_)))
            co_return std::nullopt;
        progress("recovering");
        auto status = co_await check_->query(token, options_.stop_, true);
        if (!status || (!committing && (status->state_ != ReceiptState::failed ||
                                        !compression::comparisonError(status->failure_))))
            co_return std::nullopt;
        if (status->state_ == ReceiptState::in_doubt)
        {
            if (task_)
                task_->publication_uncertain_ = true;
            throw std::runtime_error(
                "Archive publication uncertain; check the destination before retrying");
        }
        recovered_ = true;
        if (task_)
            task_->recovered_ = true;
        if (status->receipt_)
            co_return std::move(status->receipt_);
        if (status->published_)
        {
            if (task_)
                task_->published_ = status->published_;
            throw std::runtime_error("Partial archive publication: " +
                                     std::to_string(status->published_));
        }
        if (task_)
            task_->rejected_ = true;
        if (!status->failure_.empty())
            throw std::runtime_error(status->failure_);
        throw std::runtime_error("Receiver confirmed archive upload failure");
    }

    auto ArchiveUploadTransfer::verify(const ArchiveReceipt& r) const -> client::ArchiveUploadResult
    {
        if (check_ ? (!check_->expected_ || !check_->expected_->matches(r))
                   : !expectedReceipt().matches(r))
            throw std::runtime_error(
                "Archive receipt mismatch; check remote files before retrying");
        progress("committed");
        return {std::string(plan_.profile_->method_),
                std::string(plan_.profile_->codec_),
                hex(r.digest_),
                plan_.level_,
                sent_,
                r.extracted_size_,
                r.files_,
                r.directories_,
                check_ ? hex(check_->id_) : std::string{},
                recovered_,
                r.links_,
                r.skipped_,
                r.incremental_};
    }
    auto runArchiveUpload(const client::ClientOptions& options, work::WorkManager& workers,
                          const client::ArchiveUploadRequest& request,
                          pro::proxy_view<ArchiveUploadTransport> transport)
        -> cobalt::task<client::ArchiveUploadResult>
    {
        const auto active = workers.trackTransfer();
        auto permit = co_await workers.acquire(work::WorkKind::upload, options.stop_);
        co_return co_await executeArchiveUpload(options, request, permit, transport);
    }
    auto executeArchiveUpload(const client::ClientOptions& options,
                              const client::ArchiveUploadRequest& request,
                              const work::WorkPermit& permit,
                              pro::proxy_view<ArchiveUploadTransport> transport,
                              std::shared_ptr<TaskSession> task)
        -> cobalt::task<client::ArchiveUploadResult>
    {
        if ((options.mode_ == client::ResumeMode::required &&
             (options.resume_id_.empty() || !request.plan_)))
            throw std::invalid_argument("Generated archives cannot be resumed");
        if (!localPath(request.directory_).is_absolute())
            throw std::invalid_argument("Expected absolute destination");
        ArchiveUploadTransfer transfer(options, request, permit);
        transfer.task_ = std::move(task);
        auto prepare = [&]
        {
            ArchiveRequest selection{{}, request.method_, request.codec_, request.level_};
            if (!utils::compression::validConflictPolicy(request.conflict_, request.links_))
                throw std::invalid_argument("Cannot skip and preserve links");
            selection.links_ = request.links_;
            const auto absolute = [&](const fs::path& path)
            {
                // Check before absolute() can normalize away parent components.
                if ((request.base_path_ || request.links_ != compression::ArchiveLinks::off) &&
                    (path.empty() || std::find(path.begin(), path.end(), "..") != path.end()))
                    throw std::invalid_argument("Invalid relative archive source");
                return pathText(fs::absolute(path));
            };
            if (request.base_path_)
            {
                if (request.sources_.size() > archive_tree_selections)
                    throw std::invalid_argument("Too many archive sources");
                selection.base_path_ = absolute(*request.base_path_);
            }
            for (const auto& path : request.sources_)
                selection.paths_.push_back(absolute(path));
            auto plan =
                request.plan_ ? request.plan_->sending() : prepareArchive(selection, options.stop_);
            if (!plan)
            {
                if (plan.error() == ArchiveError::conflict)
                    throw std::invalid_argument(request.base_path_
                                                    ? "Overlapping archive paths"
                                                    : "Conflicting top-level archive names");
                if (request.base_path_ && plan.error() == ArchiveError::denied)
                    throw std::invalid_argument(
                        "Archive path outside base directory or access denied");
                if (plan.error() == ArchiveError::missing)
                    throw std::invalid_argument("Archive source not found");
                throw std::invalid_argument("Invalid archive selection or compression settings");
            }
            return std::move(*plan);
        };
        transfer.plan_ = co_await work::run(permit, prepare);
        auto receipt = co_await transport->send(transfer);
        auto result = transfer.verify(receipt);
        if (transfer.task_)
        {
            transfer.task_->receipt_ = std::move(receipt);
            transfer.task_->confirmed_ = true;
        }
        co_return result;
    }
} // namespace netdisk::service::transfer
