#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/core/websocket/Session.hpp"

#include <stop_token>

namespace netdisk::service::http
{
    struct BrowserDownloadIdentity;
}
namespace netdisk::core::http
{
    class Connection;
}
namespace netdisk::controller::http::security
{
    inline constexpr std::string_view archive_prepare = "/service/file/download/archive/prepare";
    inline constexpr std::string_view archive_save = "/service/file/download/archive/save";
    inline constexpr std::string_view file_prepare = "/service/file/download/prepare";
    inline constexpr std::string_view file_save = "/service/file/download/save/";
    inline constexpr std::string_view batch_item = "/service/file/batchDownload/item/";
    auto fileId(std::string_view target) -> std::string_view;
    auto fileCookie(core::http::Config& config,
                    const service::http::BrowserDownloadIdentity& identity, std::string_view id,
                    bool resume) -> std::string;
    auto downloadIdentity(core::http::Connection& connection)
        -> service::http::BrowserDownloadIdentity;
    auto sessionSignal(const service::http::BrowserDownloadIdentity& identity,
                       core::http::Config& config, boost::beast::http::verb method,
                       std::string_view target, core::websocket::Identity* session = nullptr)
        -> std::stop_token;
    auto activeSession(const service::http::BrowserDownloadIdentity& identity,
                       core::http::Config& config, boost::beast::http::verb method,
                       std::string_view target) -> bool;
    auto archiveId(std::string_view target) -> std::string_view;
    auto archiveCookie(core::http::Config& config, std::int64_t owner, std::string_view authority,
                       std::string_view id, bool clear) -> std::string;
    auto issueWebsocketTicket(core::http::Config& config, core::http::Connection& connection)
        -> std::string;
    auto isAdministrator(core::http::Connection& connection, core::http::Config& config) -> bool;
    auto verifyUserToken(core::http::RequestView& request, core::http::Config& config,
                         std::int64_t& owner, core::websocket::Identity* session = nullptr) -> bool;
} // namespace netdisk::controller::http::security
