#pragma once

#include "netdisk-cpp/service/generic/runtime/ServerStatus.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

namespace netdisk::service::grpc::status_wire
{
    namespace pb = netdisk::transfer::v1;
    void encode(const runtime::ServerStatus& r, pb::GetServerStatusResponse& o);
    auto decode(const pb::GetServerStatusResponse& o) -> runtime::ServerStatus;
} // namespace netdisk::service::grpc::status_wire

namespace netdisk::client
{
    struct ClientOptions;
}
namespace netdisk::service::grpc
{
    auto serverStatus(const client::ClientOptions& options, const std::string& token)
        -> boost::cobalt::task<runtime::ServerStatus>;
}
