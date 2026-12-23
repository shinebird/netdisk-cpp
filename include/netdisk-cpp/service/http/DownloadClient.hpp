#pragma once
#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"

namespace netdisk::service::http
{
    auto inspectFilePlan(const client::ClientOptions& options, const std::string& token,
                         const transfer::FileDeltaQuery& query)
        -> boost::cobalt::task<transfer::FileDeltaReply>;
    auto download(transfer::DownloadTransfer& transfer, const std::string& token)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::http
