#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"

#include <stdexcept>

#include <boost/url.hpp>

namespace netdisk::client
{
    inline void validateOptions(const ClientOptions& options)
    {
        const auto origin = boost::urls::parse_uri(options.server_);
        if (!origin || origin->scheme_id() != boost::urls::scheme::https ||
            origin->has_userinfo() || origin->host().empty() || origin->has_query() ||
            origin->has_fragment() ||
            (!origin->encoded_path().empty() && origin->encoded_path() != "/") ||
            (origin->has_port() && !origin->port_number()))
            throw std::invalid_argument("Expected https://host[:port]");
        if (options.http3_max_packet_ < 1200UZ || options.http3_max_packet_ > 16384UZ)
            throw std::invalid_argument("Invalid --http3-max-packet (expected 1200-16384)");
        if (options.protocol_ == Protocol::grpc)
        {
#ifndef NETDISK_ENABLE_GRPC
            throw std::invalid_argument("Client built without gRPC support");
#else
            if (!options.grpc_port_)
                throw std::invalid_argument("Missing --grpc-port");
#endif
        }
        if (options.protocol_ == Protocol::http3)
        {
#ifndef NETDISK_ENABLE_HTTP3
            throw std::invalid_argument("Client built without HTTP/3 support");
#else
            if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
                throw std::invalid_argument("HTTP/3 does not support outbound TCP proxies");
#endif
        }
    }
} // namespace netdisk::client
