#pragma once
#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"

namespace netdisk::service::http
{
    auto download(transfer::DownloadTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::DownloadResult>;
}
