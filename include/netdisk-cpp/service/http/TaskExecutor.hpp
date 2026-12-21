#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

namespace netdisk::service::http
{
    auto taskExecutor(core::http::Config& config) -> transfer::TransferTaskService::Prepare;
}
