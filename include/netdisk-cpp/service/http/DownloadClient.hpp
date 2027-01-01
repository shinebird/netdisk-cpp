#pragma once
#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"

namespace netdisk::service::http
{
    struct DownloadSession;
    auto inspectFilePlan(const client::ClientOptions& options, const std::string& token,
                         const transfer::FileDeltaQuery& query)
        -> boost::cobalt::task<transfer::FileDeltaReply>;
    auto download(transfer::DownloadTransfer& transfer, const std::string& token,
                  std::shared_ptr<DownloadSession>& session, bool reuse, bool parallel)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::http
