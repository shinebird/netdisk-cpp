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
    auto uploadExecutor(utils::ssl::TrustStore trust, ArchiveSender send)
        -> TransferTaskService::Prepare;
} // namespace netdisk::service::transfer
