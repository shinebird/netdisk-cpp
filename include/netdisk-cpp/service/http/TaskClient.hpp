#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskTransport.hpp"

namespace netdisk::service::http
{
    auto taskChannel(const client::ClientOptions& options, const std::string& token)
        -> transfer::TaskChannel;
    auto loginTaskPeer(const client::ClientOptions& options, const std::string& token,
                       const transfer::TaskRequest& request, const std::string& password)
        -> boost::cobalt::task<std::string>;
} // namespace netdisk::service::http
