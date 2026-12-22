#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <mutex>

#include <boost/asio/post.hpp>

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
        auto n = co_await stream_->read(output);
        if (!n)
        {
            // ArchiveStream joins the producer's completion future before EOF.
            eof_ = true;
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
        options_.progress_(p);
    }
    auto ArchiveUploadTransfer::digest() const -> std::string
    {
        if (!eof_ || !sent_ || sent_ != stats_->encoded_ || producer_.stop_requested())
            throw std::runtime_error("Incomplete archive");
        return stats_->digest_.digest();
    }
    auto ArchiveUploadTransfer::verify(const ArchiveReceipt& r) const -> client::ArchiveUploadResult
    {
        if (r.digest_ != digest() || r.archive_size_ != sent_ ||
            r.extracted_size_ != stats_->source_ || r.files_ != stats_->files_ ||
            r.directories_ != stats_->directories_)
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
                r.directories_};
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
        if (options.mode_ == client::ResumeMode::required)
            throw std::invalid_argument("Generated archives cannot be resumed");
        if (!localPath(request.directory_).is_absolute())
            throw std::invalid_argument("Expected absolute destination");
        ArchiveUploadTransfer transfer(options, request, permit);
        transfer.task_ = std::move(task);
        auto prepare = [&]
        {
            ArchiveRequest selection{{}, request.method_, request.codec_, request.level_};
            for (const auto& path : request.sources_)
                selection.paths_.push_back(pathText(fs::absolute(path)));
            auto plan = prepareArchive(selection, options.stop_);
            if (!plan)
            {
                if (plan.error() == ArchiveError::conflict)
                    throw std::invalid_argument("Conflicting top-level archive names");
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
