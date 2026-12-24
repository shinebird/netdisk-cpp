#include "netdisk-cpp/client/DownloadClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/http/ArchiveClient.hpp"
#include "netdisk-cpp/service/http/DownloadClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchiveClient.hpp"
    #include "netdisk-cpp/service/grpc/DownloadClient.hpp"
#endif

#include <stdexcept>
#include <utility>

#include <boost/scope/scope_exit.hpp>

namespace netdisk::client
{
    DownloadClient::DownloadClient(ClientOptions options, core::work::WorkManager& workers,
                                   FileReuse reuse)
        : options_(std::move(options)), workers_(workers), reuse_(reuse)
    {
        validateOptions(options_);
    }
    auto DownloadClient::fork(std::function<void(const Progress&)> progress) const
        -> std::unique_ptr<DownloadClient>
    {
        if (busy_ || token_.empty())
            throw std::logic_error("Login required before parallel transfer");
        auto options = options_;
        options.progress_ = std::move(progress);
        if (workers_.transfers_)
        {
            auto flow = service::transfer::admit(workers_.transfers_, 0,
                                                 service::transfer::Direction::receive);
            if (!flow)
                throw std::runtime_error("Transfer busy");
            options.flow_ = std::move(*flow);
        }
        auto result = std::make_unique<DownloadClient>(std::move(options), workers_, reuse_);
        result->token_ = token_;
        return result;
    }
    auto DownloadClient::login(std::string password) -> boost::cobalt::task<void>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Download client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        grpc_.reset();
        http_.reset();
        token_.clear();
        token_ = co_await service::http::login(options_, password);
    }
    auto extractUrl(const ClientOptions& options, core::work::WorkManager& workers,
                    DownloadRequest request) -> boost::cobalt::task<ExtractionResult>
    {
        if (!utils::compression::validConflictPolicy(request.conflict(),
                                                     utils::compression::ArchiveLinks::off) ||
            request.source_.empty() || request.archive_ || !request.task_.empty() ||
            options.protocol_ != Protocol::http || !options.server_.empty() ||
            !options.username_.empty() || options.grpc_port_)
            throw std::invalid_argument(
                "Expected a direct archive URL without Netdisk credentials");
        co_return co_await service::http::extractUrl(options, workers, request);
    }

    auto DownloadClient::extract(DownloadRequest request) -> boost::cobalt::task<ExtractionResult>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Download client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty())
            throw std::logic_error("Login required");
        if (!request.archive_ || !request.source_.empty() || !request.task_.empty() ||
            !utils::compression::validConflictPolicy(request.conflict(),
                                                     request.archive_->request_.links_))
            throw std::invalid_argument("Expected archive selection");
        if (request.incremental_)
            co_await planDownload(options_, workers_, token_, request);
        service::transfer::ArchiveTransfer archive(options_, workers_, request);
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::extractArchive(archive, token_);
#endif
        co_return co_await service::http::extractArchive(archive, token_);
    }

    auto DownloadClient::execute(DownloadRequest request) -> boost::cobalt::task<DownloadResult>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Download client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty())
            throw std::logic_error("Login required");
        if (request.archive_conflict_ != utils::compression::ArchiveConflictPolicy::error)
            throw std::invalid_argument("Skipping existing files requires archive extraction");
        if (request.archive_)
        {
            service::transfer::ArchiveTransfer archive(options_, workers_, request);
#ifdef NETDISK_ENABLE_GRPC
            if (options_.protocol_ == Protocol::grpc)
                co_return co_await service::grpc::downloadArchive(archive, token_);
#endif
            co_return co_await service::http::downloadArchive(archive, token_);
        }
        if (!request.task_.empty() &&
            (options_.mode_ == ResumeMode::off || !request.source_.empty() ||
             !request.destination_.empty() || request.confirmed_ || !request.expected_.empty()))
            throw std::invalid_argument("Resume uses the original task settings");
        service::transfer::DownloadTransfer transfer{
            options_, workers_, {options_, request}
        };
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
        {
            const bool reuse = reuse_.enabled() && request.task_.empty() && !request.delta_;
            auto current = std::move(grpc_);
            if (!reuse)
                current.reset();
            auto result = co_await service::grpc::download(transfer, token_, current);
            const bool resumed = options_.mode_ != ResumeMode::off && !result.version_.empty();
            if (reuse && (resumed ? reuse_.resumable_ : reuse_.ordinary_) &&
                !options_.stop_.stop_requested())
                grpc_ = std::move(current);
            co_return result;
        }
#endif
        const bool reuse = reuse_.enabled() && request.task_.empty() && !request.delta_;
        auto current = std::move(http_);
        if (!reuse)
            current.reset();
        auto result = co_await service::http::download(transfer, token_, current, reuse);
        const bool resumed = options_.mode_ != ResumeMode::off && !result.version_.empty();
        if (reuse && (resumed ? reuse_.resumable_ : reuse_.ordinary_) &&
            !options_.stop_.stop_requested())
            http_ = std::move(current);
        co_return result;
    }
} // namespace netdisk::client
