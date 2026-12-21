#pragma once

#include "netdisk-cpp/service/http/BrowserDownload.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include <boost/asio/steady_timer.hpp>

namespace netdisk::service::http
{
    struct ArchiveTicket
    {
            BrowserDownloadIdentity identity_;
            std::string request_;
    };

    // Each HTTP server owns its pending browser downloads. No archive data is cached.
    class ArchiveTickets : public std::enable_shared_from_this<ArchiveTickets>
    {
        public:
            static constexpr auto lifetime = pending_download_lifetime;
            static constexpr std::size_t request_limit = 1024U * 1024U;

            ArchiveTickets(boost::asio::any_io_executor executor, std::stop_token drain);
            void revokeSession(std::int64_t owner, std::string_view digest);
            auto issue(ArchiveTicket ticket, std::stop_token logout) -> std::optional<std::string>;
            auto take(std::string_view id, std::int64_t owner, std::string_view authority)
                -> std::optional<ArchiveTicket>;

        private:
            struct Pending
            {
                    ArchiveTicket ticket_;
                    boost::asio::steady_timer timer_;
            };
            boost::asio::any_io_executor executor_;
            std::mutex mutex_;
            std::map<std::string, Pending, std::less<>> pending_;
            std::stop_token drain_;
            std::stop_callback<std::function<void()>> cleanup_;
    };
} // namespace netdisk::service::http
