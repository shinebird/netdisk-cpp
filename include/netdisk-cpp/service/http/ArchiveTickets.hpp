#pragma once

#include <chrono>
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
            std::int64_t owner_;
            std::string username_, session_digest_, authority_, request_;
    };

    // Each HTTP server owns its pending browser downloads. No archive data is cached.
    class ArchiveTickets : public std::enable_shared_from_this<ArchiveTickets>
    {
        public:
            static constexpr auto lifetime = std::chrono::seconds(60);
            static constexpr std::size_t request_limit = 1024U * 1024U;

            ArchiveTickets(boost::asio::any_io_executor executor, std::stop_token drain);
            auto issue(ArchiveTicket ticket) -> std::optional<std::string>;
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
