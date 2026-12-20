#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Request.hpp"

namespace netdisk::controller::http::security
{
    auto issueWebsocketTicket(core::http::Config& config, std::int64_t owner,
                              std::string_view authority) -> std::string;
    auto verifyUserToken(core::http::RequestView& request, core::http::Config& config,
                         std::int64_t& owner) -> bool;
} // namespace netdisk::controller::http::security
