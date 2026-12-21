#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Request.hpp"

namespace netdisk::controller::http::security
{
    inline constexpr std::string_view archive_prepare = "/service/file/download/archive/prepare";
    inline constexpr std::string_view archive_save = "/service/file/download/archive/save";
    auto archiveId(std::string_view target) -> std::string_view;
    auto archiveCookie(core::http::Config& config, std::int64_t owner, std::string_view authority,
                       std::string_view id, bool clear) -> std::string;
    auto issueWebsocketTicket(core::http::Config& config, std::int64_t owner,
                              std::string_view authority) -> std::string;
    auto verifyUserToken(core::http::RequestView& request, core::http::Config& config,
                         std::int64_t& owner) -> bool;
} // namespace netdisk::controller::http::security
