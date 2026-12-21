#pragma once

#include "netdisk-cpp/client/FileClient.hpp"

namespace netdisk::service::http
{
    auto listFiles(const client::ClientOptions& options, const std::string& token,
                   const std::string& path, const client::FileConsumer& consume)
        -> boost::cobalt::task<void>;
    auto fileInfo(const client::ClientOptions& options, const std::string& token,
                  const std::string& path) -> boost::cobalt::task<files::FileDetails>;
} // namespace netdisk::service::http
