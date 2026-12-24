#pragma once

#include "netdisk-cpp/service/generic/runtime/ServerStatus.hpp"

#include <boost/json.hpp>

namespace netdisk::service::http::status_wire
{
    namespace json = boost::json;
    auto encode(const runtime::ServerStatus& r) -> json::object;
    auto decode(const json::object& o) -> runtime::ServerStatus;
} // namespace netdisk::service::http::status_wire

namespace netdisk::client
{
    struct ClientOptions;
}
namespace netdisk::service::http
{
    auto serverStatus(const client::ClientOptions& options, const std::string& token)
        -> boost::cobalt::task<runtime::ServerStatus>;
}
