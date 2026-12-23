#pragma once

#include "netdisk-cpp/client/FileClient.hpp"

namespace netdisk::service::grpc
{
    auto listFiles(const client::ClientOptions& options, const std::string& token,
                   const std::string& path, const client::FileConsumer& consume, bool inspect)
        -> boost::cobalt::task<void>;
    auto searchFiles(const client::ClientOptions& options, const std::string& token,
                     const files::SearchOptions& query, const client::FileConsumer& consume,
                     const client::SearchObserver& observe)
        -> boost::cobalt::task<files::SearchProgress>;
    auto fileInfo(const client::ClientOptions& options, const std::string& token,
                  const std::string& path, const files::QueryOptions& query)
        -> boost::cobalt::task<files::FileDetails>;
} // namespace netdisk::service::grpc
