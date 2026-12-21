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
        if (options.protocol_ == Protocol::grpc)
        {
#ifndef NETDISK_ENABLE_GRPC
            throw std::invalid_argument("Client built without gRPC support");
#else
            if (!options.grpc_port_)
                throw std::invalid_argument("Missing --grpc-port");
#endif
        }
    }
} // namespace netdisk::client
