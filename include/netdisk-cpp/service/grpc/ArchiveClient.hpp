#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"

namespace netdisk::service::grpc
{
    auto extractArchive(transfer::ArchiveTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::ExtractionResult>;
    auto downloadArchive(transfer::ArchiveTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::grpc
