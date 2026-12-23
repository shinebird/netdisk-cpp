#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskTransport.hpp"

#include <boost/json/fwd.hpp>

namespace netdisk::service::http
{
    auto decodeTask(const boost::json::value& value) -> transfer::TaskSnapshot;
    auto supportsArchiveDownload(const client::ClientOptions& options, const std::string& token,
                                 std::string_view method, std::string_view codec, int level,
                                 std::size_t tree_entries = 0, std::size_t request_bytes = 0,
                                 bool links = false) -> boost::cobalt::task<bool>;
    auto taskChannel(const client::ClientOptions& options, const std::string& token)
        -> transfer::TaskChannel;
    auto loginTaskPeer(const client::ClientOptions& options, const std::string& token,
                       const transfer::TaskRequest& request, const std::string& password)
        -> boost::cobalt::task<std::string>;
} // namespace netdisk::service::http
