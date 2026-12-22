#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

namespace netdisk::service::transfer
{
    using PullReader = boost::cobalt::task<void> (*)(ArchiveTransfer&, const std::string&,
                                                     TaskSession&);
    auto pullExecutor(core::work::WorkManager& workers, utils::ssl::TrustStore trust,
                      PullReader read) -> TransferTaskService::Prepare;
} // namespace netdisk::service::transfer
