#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"

namespace netdisk::service::http
{
    auto downloadArchive(transfer::ArchiveTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::DownloadResult>;
}
