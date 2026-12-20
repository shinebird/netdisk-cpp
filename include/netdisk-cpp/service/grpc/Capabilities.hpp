#pragma once

#include "netdisk/transfer/v1/transfer.pb.h"

namespace netdisk::service::grpc
{
    void getCapabilities(::netdisk::transfer::v1::GetCapabilitiesResponse& response);
} // namespace netdisk::service::grpc
