#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

namespace netdisk::service::grpc
{
    auto prepareGrpcUpload(transfer::TaskRequest request, const utils::ssl::TrustStore& trust)
        -> transfer::TransferTaskService::Operation;
} // namespace netdisk::service::grpc
