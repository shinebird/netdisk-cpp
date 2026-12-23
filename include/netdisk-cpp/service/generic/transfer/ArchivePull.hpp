#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

namespace netdisk::service::transfer
{
    using PullReader = boost::cobalt::task<void> (*)(ArchiveTransfer&, const std::string&,
                                                     TaskSession&);
    using PullPlanner = boost::cobalt::task<void> (*)(const client::ClientOptions&,
                                                      core::work::WorkManager&, const std::string&,
                                                      client::DownloadRequest&);
    auto pullExecutor(core::work::WorkManager& workers, utils::ssl::TrustStore trust,
                      PullReader read, PullPlanner plan) -> TransferTaskService::Prepare;
} // namespace netdisk::service::transfer
