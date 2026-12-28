#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"

#include <boost/cobalt/task.hpp>

namespace netdisk::service::http3
{
    auto downloadArchive(const transfer::ArchiveRequest& request,
                         core::http3::ResponseStream& response, core::http::Config& config)
        -> boost::cobalt::task<void>;

    auto downloadFile(const service::http::DownloadOptions& options,
                      const core::http3::Request& request, core::http3::ResponseStream& response,
                      core::http::Config& config) -> boost::cobalt::task<void>;
} // namespace netdisk::service::http3
