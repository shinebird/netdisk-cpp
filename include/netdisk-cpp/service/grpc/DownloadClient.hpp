#pragma once
#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"

namespace netdisk::service::grpc
{
    auto download(transfer::DownloadTransfer& transfer, const std::string& token,
                  std::shared_ptr<DownloadSession>& session)
        -> boost::cobalt::task<client::DownloadResult>;
}
