#include "netdisk-cpp/client/UploadClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/UploadClient.hpp"
#endif

#include <stdexcept>
#include <utility>

#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::client
{
    UploadClient::UploadClient(ClientOptions options, core::work::WorkManager& workers)
        : options_(std::move(options)), workers_(workers)
    {
        const auto origin = boost::urls::parse_uri(options_.server_);
        if (!origin || origin->scheme_id() != boost::urls::scheme::https ||
            origin->has_userinfo() || origin->host().empty() || origin->has_query() ||
            origin->has_fragment() ||
            (!origin->encoded_path().empty() && origin->encoded_path() != "/") ||
            (origin->has_port() && !origin->port_number()))
            throw std::invalid_argument("Expected https://host[:port]");
        if (options_.protocol_ == Protocol::grpc)
        {
#ifndef NETDISK_ENABLE_GRPC
            throw std::invalid_argument("Client built without gRPC support");
#else
            if (!options_.grpc_port_)
                throw std::invalid_argument("Missing --grpc-port");
#endif
        }
    }
    auto UploadClient::login(std::string password) -> boost::cobalt::task<void>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        grpc_.reset();
        token_.clear();
        token_ = co_await service::http::login(options_, password);
    }
    auto UploadClient::execute(Request request) -> boost::cobalt::task<Result>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("Upload client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        if (token_.empty())
            throw std::logic_error("Login required");
        service::transfer::Transfer transfer{options_, workers_, {}, {}};
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::upload(transfer, request, token_, grpc_);
#endif
        co_return co_await service::http::upload(transfer, request, token_);
    }
} // namespace netdisk::client
