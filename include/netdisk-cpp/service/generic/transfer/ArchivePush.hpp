#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

namespace netdisk::service::transfer
{
    using ArchiveSender = boost::cobalt::task<void> (*)(const client::ClientOptions&,
                                                        const client::ArchiveUploadRequest&,
                                                        const std::string&,
                                                        const core::work::WorkPermit&,
                                                        std::shared_ptr<TaskSession>);
    using PushPlanner = boost::cobalt::task<void> (*)(const client::ClientOptions&,
                                                      core::work::WorkManager&, const std::string&,
                                                      client::ArchiveUploadRequest&);
    auto uploadExecutor(core::work::WorkManager& workers, utils::ssl::TrustStore trust,
                        ArchiveSender send, PushPlanner plan) -> TransferTaskService::Prepare;
} // namespace netdisk::service::transfer
