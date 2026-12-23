#include "netdisk-cpp/service/generic/transfer/ArchiveExtraction.hpp"
#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveBuffer.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"      // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <array>
#include <chrono>
#include <exception>
#include <optional>

#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace compression = utils::compression;
    namespace cobalt = boost::cobalt;
    namespace asio = boost::asio;

    auto ArchiveReceiver::append(std::uint64_t offset, std::span<const char> data)
        -> cobalt::task<bool>
    {
        if (data.empty() || data.size() > chunk_bytes || offset != received_)
            throw UploadError(Issue::invalid, "Invalid archive chunk");
        if (data.size() > (1ULL << 40) - received_)
            throw UploadError(Issue::limit, "Archive too large");
        if (!co_await input_.write(data))
            co_return false;
        received_ += data.size();
        co_return true;
    }
    namespace
    {
        struct Extraction
        {
                Extraction(const cobalt::executor& ex, detail::ExtractionTarget& target,
                           std::stop_token stop)
                    : input_(ex), target_(target), stop_(stop), executor_(ex)
                {
                }
                ArchiveBuffer input_;
                detail::ExtractionTarget& target_;
                std::stop_source network_;
                std::stop_token stop_;
                cobalt::executor executor_;
                std::chrono::steady_clock::time_point last_{};
                std::string current_;

                void report(const char* phase, std::uint64_t received,
                            const compression::StagedExtraction& stage, bool force = false)
                {
                    if (!target_.client_ || !target_.client_->progress_)
                        return;
                    const auto now = std::chrono::steady_clock::now();
                    if (!force && now - last_ < std::chrono::milliseconds(200))
                        return;
                    last_ = now;
                    client::Progress snapshot{.phase_ = phase,
                                              .name_ = current_,
                                              .sent_ = received,
                                              .unknown_size_ = true,
                                              .files_ = stage.files(),
                                              .source_bytes_ = stage.bytes(),
                                              .extracting_ = true,
                                              .skipping_ = stage.skipped()};
                    if (snapshot.skipping_ && comparesExisting(snapshot.skipping_->policy_))
                        snapshot.compared_ = stage.compared();
                    // Only the network strand calls the user's progress handler.
                    asio::post(executor_, [notify = target_.client_->progress_,
                                           p = std::move(snapshot)] { notify(p); });
                }

                // Written by the network strand before finishWriting, read after EOF under
                // the buffer mutex. An aborted transport never supplies a valid digest.
                std::optional<std::string> expected_;
                void check() const
                {
                    if (stop_.stop_requested() ||
                        (target_.plan_ && target_.plan_->recovery_ &&
                         target_.plan_->recovery_->pause_.stop_requested()))
                        throw work::WorkException(work::WorkError::cancelled);
                }
                auto unpack() -> ArchiveReceipt
                {
                    check();
                    compression::StagedExtraction stage(
                        target_.root_, target_.conflict_,
                        target_.client_ ? target_.client_->state_dir_ : std::filesystem::path{},
                        target_.links_);
                    auto recovery = target_.plan_ ? target_.plan_->recovery_ : nullptr;
                    boost::scope::scope_exit paused(
                        [&]
                        {
                            if (recovery)
                            {
                                recovery->pause(stage);
                                recovery->inDoubt();
                            }
                        });
                    if (recovery)
                        recovery->begin(stage);

                    utils::Sha256 hash;
                    std::uint64_t bytes{};
                    auto read = [&](std::span<char> output)
                    {
                        check();
                        auto n = input_.read(output);
                        check();
                        if (n)
                        {
                            hash.add({output.data(), n});
                            bytes += n;
                            if (target_.task_)
                                target_.task_->extra_bytes_ = bytes;
                            report(current_.empty() ? "receiving" : "extracting", bytes, stage);
                        }
                        return n;
                    };
                    compression::ExtractionProgress progress{.stop_ = stop_, .stage_ = &stage};
                    std::shared_ptr<TransferFile> current;
                    if (auto* task = target_.task_)
                    {
                        progress.update_ = [&, task](const std::filesystem::path& path,
                                                     std::int64_t size, std::uint64_t done)
                        {
                            check();
                            if (!done)
                            {
                                current = std::make_shared<TransferFile>();
                                current->name_ = pathText(path);
                                current->size_ = size;
                                current->id_ = task->completed_.load() + 1;
                                task->file_.write(current);
                            }
                            current->written_ = done;
                            task->total_ = stage.bytes();
                            task->compared_ = stage.compared();
                            if (auto skipped = stage.skipped())
                            {
                                task->skipped_files_ = skipped->files_;
                                task->skipped_bytes_ = skipped->bytes_;
                            }
                        };
                        progress.completed_ = [task, &stage]
                        {
                            task->compared_ = stage.compared();
                            if (auto skipped = stage.skipped())
                            {
                                task->skipped_files_ = skipped->files_;
                                task->skipped_bytes_ = skipped->bytes_;
                            }
                            ++task->completed_;
                        };
                    }
                    else if (target_.client_)
                    {
                        progress.update_ =
                            [&](const std::filesystem::path& path, std::int64_t, std::uint64_t done)
                        {
                            check();
                            const bool first = current_.empty();
                            if (!done)
                                current_ = pathText(path);
                            report("extracting", bytes, stage, first);
                        };
                        progress.detected_ = [&](std::string_view format, std::string_view filter)
                        {
                            target_.format_ = format;
                            target_.filter_ = filter;
                        };
                    }
                    if (target_.plan_)
                        target_.plan_->bind(progress);
                    if (recovery)
                    {
                        progress.completed_ = [&, original = std::move(progress.completed_)]
                        {
                            recovery->completed(stage);
                            if (original)
                                original();
                        };
                    }

                    if (target_.task_ && target_.plan_ && target_.plan_->stats_.delta_)
                        target_.task_->deltaProgress("rebuilding");
                    compression::extractArchive(read, target_.root_, target_.method_, {}, progress);
                    // A tar reader can stop before the last padding or even before the
                    // transport commit. Digest every byte and wait for clean EOF.
                    std::array<char, 64 * 1024> rest;
                    while (read(rest))
                    {
                    }
                    check();
                    if (target_.task_ && target_.plan_ && target_.plan_->stats_.delta_)
                        target_.task_->deltaProgress("verifying");
                    report("verifying", bytes, stage, true);
                    auto digest = hash.digest();
                    if (!expected_ || !bytes)
                        throw UploadError(Issue::invalid, "Incomplete archive transfer");
                    if ((!target_.client_ || !expected_->empty()) && *expected_ != digest)
                        throw UploadError(Issue::digest, "Archive digest mismatch");
                    ArchiveReceipt result{bytes, stage.bytes(), stage.files(), stage.directories(),
                                          std::move(digest)};
                    result.skipped_ = stage.skipped();
                    if (target_.plan_)
                    {
                        target_.plan_->verify(stop_);
                        const auto& stats = target_.plan_->stats_;
                        if (!result.skipped_ || result.skipped_->files_ ||
                            stage.files() != stats.transferred_.files_ ||
                            stage.bytes() != stats.transferred_.bytes_)
                            throw compression::ComparisonFailure("DESTINATION_CHANGED");
                        result.incremental_ = stats;
                    }

                    if (stage.acceptsLinks())
                        result.links_ = stage.prepareLinks([&] { check(); });
                    const bool held = recovery && recovery->publishing(stage, stop_);
                    if (target_.claim_)
                        target_.claim_->publishing(result);
                    try
                    {
                        if (target_.task_ && target_.plan_ && target_.plan_->stats_.delta_)
                            target_.task_->deltaProgress("publishing");
                        report("publishing", bytes, stage, true);
                        // A sealed all-reuse plan can legitimately carry just the tar terminator.
                        // Keep rejecting unplanned empty archives in StagedExtraction.
                        check();
                        if (!target_.plan_ || held || stage.files() || stage.directories())
                            stage.publish([&] { check(); });
                    }
                    catch (const compression::ComparisonFailure& e)
                    {
                        if (target_.claim_)
                            target_.claim_->fail(stage.published(), e.what());
                        if (stage.published())
                            throw PartialPublication(stage.published());
                        throw;
                    }
                    catch (...)
                    {
                        if (target_.claim_)
                            target_.claim_->fail(stage.published());
                        if (stage.published())
                            throw PartialPublication(stage.published());
                        throw;
                    }
                    if (target_.claim_)
                        target_.claim_->commit();
                    if (recovery)
                        recovery->commit();
                    return result;
                }
        };
        auto start(asio::executor_arg_t, cobalt::executor, const work::WorkPermit& permit,
                   Extraction& job) -> cobalt::promise<ArchiveReceipt>
        {
            boost::scope::scope_exit wake(
                [&]
                {
                    job.input_.finishReading();
                    // An invalid archive may be detected while the peer is stalled on a read.
                    if (job.target_.client_)
                        job.network_.request_stop();
                });
            auto extract = [&]
            {
                boost::scope::scope_exit finish(
                    [&]
                    {
                        if (job.target_.claim_)
                            job.target_.claim_->failReceiving();
                    });
                try
                {
                    return job.unpack();
                }
                catch (const compression::ComparisonFailure& e)
                {
                    if (job.target_.claim_)
                        job.target_.claim_->failReceiving(e.what());
                    throw UploadError(std::string_view(e.what()) == "DESTINATION_COMPARE_FAILED"
                                          ? Issue::denied
                                          : Issue::exists,
                                      e.what());
                }
                catch (const compression::InvalidArchive&)
                {
                    throw UploadError(Issue::invalid, "Invalid archive");
                }
                catch (const compression::ExistingFile&)
                {
                    throw UploadError(Issue::exists, "File already exists");
                }
                catch (const compression::ArchiveLimit&)
                {
                    throw UploadError(Issue::limit, "Archive limit exceeded");
                }
                catch (const std::system_error& e)
                {
                    auto code = e.code();
                    if (code == std::errc::not_a_directory || code == std::errc::file_exists ||
                        code == std::errc::too_many_symbolic_link_levels ||
                        code == std::errc::device_or_resource_busy)
                        throw UploadError(Issue::conflict, "Conflicting archive path");
                    throw;
                }
            };
            co_return co_await work::run(permit, extract);
        }
    } // namespace
    auto detail::receiveStaged(work::WorkManager& workers, ExtractionTarget& target,
                               pro::proxy_view<ArchiveBodySource> source, std::stop_token stop)
        -> cobalt::task<ArchiveReceipt>
    {
        const auto active = workers.trackTransfer();
        auto permit = co_await workers.acquire(
            target.client_ ? work::WorkKind::extraction : work::WorkKind::stream_input, stop);
        co_return co_await receiveStaged(permit, target, source, stop);
    }

    auto detail::receiveStaged(const work::WorkPermit& permit, ExtractionTarget& target,
                               pro::proxy_view<ArchiveBodySource> source, std::stop_token stop)
        -> cobalt::task<ArchiveReceipt>
    {
        const auto& root = target.root_;
        auto validate = [&]
        {
            for (const auto& part : root.relative_path())
                if (part == ".." || utils::filesystem::reservedUploadPath(part))
                    throw UploadError(Issue::denied, "Reserved destination");
            if (utils::filesystem::reservedUploadPath(root))
                throw UploadError(Issue::denied, "Reserved destination");
            if (target.claim_)
                target.claim_->beginReceiving();
        };
        const auto ex = co_await cobalt::this_coro::executor;
        auto buffer = std::make_unique<Extraction>(ex, target, stop);
        auto& job = *buffer;
        std::stop_callback cancel(stop,
                                  [&]
                                  {
                                      job.network_.request_stop();
                                      job.input_.cancel();
                                  });

        auto pause = target.plan_ && target.plan_->recovery_
                         ? target.plan_->recovery_->pause_.get_token()
                         : std::stop_token{};
        std::stop_callback paused(pause,
                                  [&]
                                  {
                                      job.network_.request_stop();
                                      job.input_.cancel();
                                  });
        co_await work::run(permit, validate);
        std::exception_ptr startup_failure;
        std::optional<cobalt::promise<ArchiveReceipt>> extraction;
        try
        {
            extraction.emplace(start(asio::executor_arg, ex, permit, job));
        }
        catch (...)
        {
            startup_failure = std::current_exception();
        }
        if (startup_failure)
        {
            if (target.claim_)
            {
                auto finish = [&] { target.claim_->failReceiving(); };
                co_await work::run(permit, finish);
            }
            std::rethrow_exception(startup_failure);
        }
        ArchiveReceiver receiver(job.input_, job.network_.get_token());
        std::exception_ptr failure;
        try
        {
            auto digest = co_await source->receive(receiver);
            if (digest.size() == 32 || (target.client_ && digest.empty()))
                job.expected_ = std::move(digest);
        }
        catch (...)
        {
            if (!job.network_.stop_requested() || stop.stop_requested())
                failure = std::current_exception();
        }
        job.input_.finishWriting();
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        ArchiveReceipt result;
        try
        {
            result = co_await *extraction;
        }
        catch (...)
        {
            if (!failure)
                throw;
        }
        if (failure)
            std::rethrow_exception(failure);
        co_return result;
    }

    auto extractDownload(const client::ClientOptions& options, work::WorkManager& workers,
                         const client::DownloadRequest& request, std::string_view method,
                         pro::proxy_view<ArchiveDownloadSource> source)
        -> cobalt::task<client::ExtractionResult>
    {
        if ((options.mode_ == client::ResumeMode::required &&
             (options.resume_id_.empty() || !request.plan_)) ||
            !request.destination_.is_absolute() ||
            (!request.expected_.empty() && request.expected_.size() != 32))
            throw std::invalid_argument("Invalid archive extraction options");
        struct Body
        {
                pro::proxy_view<ArchiveDownloadSource> source_;
                const std::string& expected_;
                auto receive(ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    co_await source_->receive(receiver);
                    co_return expected_;
                }
        };
        Body body{source, request.expected_};
        detail::ExtractionTarget target{request.destination_, method, request.conflict(), &options};
        if (request.archive_)
            target.links_ = request.archive_->request_.links_;
        target.plan_ = request.plan_;
        auto receipt = co_await detail::receiveStaged(
            workers, target, pro::make_proxy_view<ArchiveBodySource>(body), options.stop_);
        co_return client::ExtractionResult{std::move(target.format_), std::move(target.filter_),
                                           hex(receipt.digest_),      receipt.archive_size_,
                                           receipt.extracted_size_,   receipt.files_,
                                           receipt.directories_,      receipt.links_,
                                           receipt.skipped_,          receipt.incremental_};
    }
} // namespace netdisk::service::transfer
