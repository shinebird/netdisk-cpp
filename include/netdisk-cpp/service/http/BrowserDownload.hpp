#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include <boost/asio/steady_timer.hpp>

#include <boost/beast/http/status.hpp>

namespace netdisk::service::http
{
    inline constexpr auto pending_download_lifetime = std::chrono::seconds(60);

    struct BrowserDownloadIdentity
    {
            std::int64_t owner_;
            std::string username_, session_digest_, authority_;

            auto matches(std::int64_t owner, std::string_view authority) const -> bool
            {
                return owner_ == owner && authority_ == authority;
            }
    };

    auto newDownloadId() -> std::string;

    struct FileDownloadTicket
    {
            BrowserDownloadIdentity identity_;
            std::filesystem::path source_, canonical_;
            bool directory_{};
            std::string version_;
            // Never extend the directory cache lifetime. Publish its identity before allowing
            // ranges.
            std::weak_ptr<void> storage_;
            std::atomic_bool ready_{};
    };

    struct FileClaim
    {
            std::shared_ptr<FileDownloadTicket> ticket_;
            bool first_{};
            std::string cookie_;
    };

    class FileDownloads : public std::enable_shared_from_this<FileDownloads>
    {
        public:
            static constexpr auto retention = std::chrono::hours(2);
            FileDownloads(boost::asio::any_io_executor executor, std::stop_token drain);
            void revokeSession(std::int64_t owner, std::string_view digest);
            auto issue(std::shared_ptr<FileDownloadTicket> ticket, std::stop_token logout)
                -> std::optional<std::string>;
            auto claim(std::string_view id, std::int64_t owner, std::string_view authority,
                       bool range) -> std::expected<FileClaim, boost::beast::http::status>;
            void erase(std::string_view id);

        private:
            using Clock = std::chrono::steady_clock;
            struct Entry
            {
                    std::shared_ptr<FileDownloadTicket> ticket_;
                    boost::asio::steady_timer timer_;
                    std::optional<Clock::time_point> last_use_;
            };
            boost::asio::any_io_executor executor_;
            std::mutex mutex_;
            std::map<std::string, Entry, std::less<>> entries_;
            std::stop_token drain_;
            std::stop_callback<std::function<void()>> cleanup_;
            void expire(const std::string& id, Entry& entry, Clock::time_point deadline);
            auto makeRoom(std::int64_t owner) -> bool;
    };
} // namespace netdisk::service::http
