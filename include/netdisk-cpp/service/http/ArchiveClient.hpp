#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"

namespace netdisk::service::http
{
    auto readTaskArchive(transfer::ArchiveTransfer& transfer, const std::string& token,
                         transfer::TaskSession& session) -> boost::cobalt::task<void>;
    auto extractArchive(transfer::ArchiveTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::ExtractionResult>;
    auto extractUrl(const client::ClientOptions& options, core::work::WorkManager& workers,
                    const client::DownloadRequest& request)
        -> boost::cobalt::task<client::ExtractionResult>;
    auto downloadArchive(transfer::ArchiveTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::http
