#pragma once

#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"

namespace netdisk::client
{
    auto inspectFiles(const ClientOptions&, core::work::WorkManager&, std::string,
                      const std::vector<Request>&, const std::vector<DownloadRequest>&)
        -> boost::cobalt::task<service::transfer::PreflightReport>;
}
