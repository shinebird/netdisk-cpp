#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskTransport.hpp"

namespace netdisk::service::grpc
{
    auto taskChannel(const client::ClientOptions& options, const std::string& token)
        -> transfer::TaskChannel;
}
