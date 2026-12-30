#include "netdisk-cpp/client/UploadClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/UploadClient.hpp"
#endif
#ifdef NETDISK_ENABLE_HTTP3
    #include "Http3Policy.hpp"
    #include "netdisk-cpp/service/http3/UploadClient.hpp"
#endif

#include <stdexcept>
#include <utility>

#include <boost/scope/scope_exit.hpp>

namespace netdisk::client
{
    UploadClient::UploadClient(ClientOptions options, core::work::WorkManager& workers,
                               FileReuse reuse)
        : options_(std::move(options)), workers_(workers), reuse_(reuse)
    {
        validateOptions(options_);
    }
    auto UploadClient::fork(std::function<void(const Progress&)> progress) const
        -> std::unique_ptr<UploadClient>
    {
        if (busy_ || token_.empty())
            throw std::logic_error("Login required before parallel transfer");
        auto options = options_;
        options.progress_ = std::move(progress);
        if (workers_.transfers_)
        {
            auto flow = service::transfer::admit(workers_.transfers_, 0,
                                                 service::transfer::Direction::send);
            if (!flow)
                throw std::runtime_error("Transfer busy");
            options.flow_ = std::move(*flow);
        }
        auto result = std::make_unique<UploadClient>(std::move(options), workers_, reuse_);
        result->token_ = token_;
        if (reuse_.enabled() && http3_)
        {
            result->http3_ = http3_;
            result->http3_port_cache_ = http3_port_cache_;
            result->http3_probed_ = http3_probed_;
        }
        return result;
    }
    auto UploadClient::login(std::string password) -> boost::cobalt::task<void>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        grpc_.reset();
        http_.reset();
        http3_.reset();
        http3_port_cache_.reset();
        http3_probed_ = false;
        token_.clear();
        token_ = co_await service::http::login(options_, password);
#ifdef NETDISK_ENABLE_HTTP3
        if (reuse_.enabled() &&
            (options_.protocol_ == Protocol::http3 || options_.protocol_ == Protocol::http3_auto))
            http3_ = service::http3::makeUploadSession();
#endif
    }
    auto UploadClient::uploadArchive(ArchiveUploadRequest request)
        -> boost::cobalt::task<ArchiveUploadResult>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty())
            throw std::logic_error("Login required");
        if (request.incremental_)
            co_await planUpload(options_, workers_, token_, request);
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::uploadArchive(options_, workers_, request, token_,
                                                            grpc_);
#endif
#ifdef NETDISK_ENABLE_HTTP3
        if (options_.protocol_ == Protocol::http3 || options_.protocol_ == Protocol::http3_auto)
        {
            const bool auto_mode = options_.protocol_ == Protocol::http3_auto;
            if (!http3_probed_)
            {
                http3_port_cache_ =
                    co_await service::http3::discoverUploadPort(options_, token_, http3_);
                http3_probed_ = true;
            }
            if (!http3_port_cache_)
            {
                http3_.reset();
                if (!auto_mode)
                    throw std::runtime_error("Server does not advertise HTTP/3 upload support");
            }
            else
            {
                service::http3::Attempt attempt;
                try
                {
                    co_return co_await service::http3::uploadArchive(
                        options_, workers_, request, token_, http3_, *http3_port_cache_, attempt);
                }
                catch (const core::http3::Failure& failure)
                {
                    http3_.reset();
                    if (!tryHttpFallback(options_, attempt, failure))
                        throw;
                    http3_port_cache_.reset();
                }
            }
        }
#endif
        co_return co_await service::http::uploadArchive(options_, workers_, request, token_);
    }
    auto UploadClient::receipt(std::string id)
        -> boost::cobalt::task<service::transfer::ArchiveStatus>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty() || id.size() != 16)
            throw std::invalid_argument("Expected login and archive receipt ID");
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::lookupArchive(options_, token_, id);
#endif
#ifdef NETDISK_ENABLE_HTTP3
        if (options_.protocol_ == Protocol::http3 || options_.protocol_ == Protocol::http3_auto)
        {
            const bool auto_mode = options_.protocol_ == Protocol::http3_auto;
            if (!http3_probed_)
            {
                http3_port_cache_ =
                    co_await service::http3::discoverUploadPort(options_, token_, http3_);
                http3_probed_ = true;
            }
            if (!http3_port_cache_)
            {
                http3_.reset();
                if (!auto_mode)
                    throw std::runtime_error("Server does not advertise HTTP/3 upload support");
            }
            else
            {
                service::http3::Attempt attempt;
                try
                {
                    co_return co_await service::http3::lookupArchive(options_, token_, id, http3_,
                                                                     *http3_port_cache_, attempt);
                }
                catch (const core::http3::Failure& failure)
                {
                    http3_.reset();
                    if (!tryHttpFallback(options_, attempt, failure))
                        throw;
                    http3_port_cache_.reset();
                }
            }
        }
#endif
        co_return co_await service::http::lookupArchive(options_, token_, id);
    }
    auto UploadClient::execute(Request request) -> boost::cobalt::task<Result>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty())
            throw std::logic_error("Login required");
        service::transfer::Transfer transfer{options_, workers_, {}, {}};
        const bool files = request.action_ == Action::upload && !request.delta_;
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
        {
            if (!reuse_.enabled())
                co_return co_await service::grpc::upload(transfer, request, token_, grpc_);
            auto current = std::move(grpc_);
            if (!files)
                current.reset();
            auto result = co_await service::grpc::upload(transfer, request, token_, current);
            if (files && !options_.stop_.stop_requested() &&
                ((reuse_.ordinary_ && result.state_ == "UPLOADED") ||
                 (reuse_.resumable_ && result.state_ == "COMMITTED")))
                grpc_ = std::move(current);
            co_return result;
        }
#endif
#ifdef NETDISK_ENABLE_HTTP3
        if (options_.protocol_ == Protocol::http3 || options_.protocol_ == Protocol::http3_auto)
        {
            const bool auto_mode = options_.protocol_ == Protocol::http3_auto;
            const bool reuse = files && reuse_.enabled();
            auto current = reuse ? http3_ : std::shared_ptr<service::http3::UploadSession>{};
            if (reuse && !current)
                current = http3_ = service::http3::makeUploadSession();
            if (!http3_probed_)
            {
                http3_port_cache_ =
                    co_await service::http3::discoverUploadPort(options_, token_, current);
                http3_probed_ = true;
            }
            if (!http3_port_cache_)
            {
                current.reset();
                if (!reuse)
                    http3_.reset();
                if (!auto_mode)
                    throw std::runtime_error("Server does not advertise HTTP/3 upload support");
            }
            else
            {
                service::http3::Attempt attempt;
                try
                {
                    auto result = co_await service::http3::upload(
                        transfer, request, token_, current, *http3_port_cache_, attempt);
                    if (reuse && !options_.stop_.stop_requested() &&
                        ((reuse_.ordinary_ && result.state_ == "UPLOADED") ||
                         (reuse_.resumable_ && result.state_ == "COMMITTED")))
                        http3_ = std::move(current);
                    co_return result;
                }
                catch (const service::transfer::UploadError&)
                {
                    current.reset();
                    throw;
                }
                catch (const core::http3::Failure& failure)
                {
                    current.reset();
                    attempt.local_effect_ =
                        !transfer.task_.task_.empty() || !transfer.task_.id_.empty();
                    if (!tryHttpFallback(options_, attempt, failure))
                        throw;
                    http3_port_cache_.reset();
                }
            }
        }
#endif
        auto current = std::move(http_);
        if (!files)
            current.reset();
        auto result = co_await service::http::upload(transfer, request, token_, current);
        if (files && !options_.stop_.stop_requested() &&
            ((reuse_.ordinary_ && result.state_ == "UPLOADED") ||
             (reuse_.resumable_ && result.state_ == "COMMITTED")))
            http_ = std::move(current);
        co_return result;
    }
} // namespace netdisk::client
