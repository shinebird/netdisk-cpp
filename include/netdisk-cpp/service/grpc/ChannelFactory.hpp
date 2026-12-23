#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"

#include <memory>

#include <grpcpp/channel.h>

namespace netdisk::service::grpc
{
    auto createChannel(const client::ClientOptions& options, bool direct = false)
        -> std::shared_ptr<::grpc::Channel>;
}
