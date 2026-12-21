#include "netdisk-cpp/service/http/BrowserDownload.hpp"

#include <array>
#include <iterator>
#include <stdexcept>
#include <utility>

#include <boost/algorithm/hex.hpp>

#include <openssl/rand.h>

namespace netdisk::service::http
{
    auto newDownloadId() -> std::string
    {
        std::array<unsigned char, 16> random{};
        if (RAND_bytes(random.data(), random.size()) != 1)
            throw std::runtime_error("Unable to generate download identifier");
        std::string id;
        boost::algorithm::hex_lower(random, std::back_inserter(id));
        return id;
    }

    FileDownloads::FileDownloads(boost::asio::any_io_executor executor, std::stop_token drain)
        : executor_(std::move(executor)), drain_(drain),
          cleanup_(drain,
                   [this]
                   {
                       const std::lock_guard lock(mutex_);
                       entries_.clear();
                   })
    {
    }

    void FileDownloads::expire(const std::string& id, Entry& entry, Clock::time_point deadline)
    {
        entry.timer_.expires_at(deadline);
        entry.timer_.async_wait(
            [weak = weak_from_this(), id, deadline](boost::system::error_code ec)
            {
                if (ec)
                    return;
                if (auto self = weak.lock())
                {
                    const std::lock_guard lock(self->mutex_);
                    auto it = self->entries_.find(id);
                    // A queued preparation timeout must not remove a newly claimed download.
                    if (it != self->entries_.end() && it->second.timer_.expiry() == deadline)
                        self->entries_.erase(it);
                }
            });
    }

    void FileDownloads::revokeSession(std::int64_t owner, std::string_view digest)
    {
        const std::lock_guard lock(mutex_);
        std::erase_if(entries_,
                      [&](const auto& item)
                      {
                          const auto& identity = item.second.ticket_->identity_;
                          return identity.owner_ == owner && identity.session_digest_ == digest;
                      });
    }

    auto FileDownloads::issue(std::shared_ptr<FileDownloadTicket> ticket, std::stop_token logout)
        -> std::optional<std::string>
    {
        const auto id = newDownloadId();
        const std::lock_guard lock(mutex_);
        if (drain_.stop_requested() || !logout.stop_possible() || logout.stop_requested())
            return {};
        const auto now = Clock::now();
        std::erase_if(entries_,
                      [now](const auto& item) { return item.second.timer_.expiry() <= now; });
        std::size_t user{}, total{};
        for (const auto& [key, item] : entries_)
        {
            if (item.last_use_)
                continue;
            ++total;
            if (item.ticket_->identity_.owner_ == ticket->identity_.owner_)
                ++user;
        }
        if (user >= 4 || total >= 64)
            return {};
        auto [it, inserted] = entries_.try_emplace(
            id, std::move(ticket), boost::asio::steady_timer(executor_), std::nullopt);
        if (!inserted)
            throw std::runtime_error("Duplicate download identifier");
        expire(id, it->second, now + pending_download_lifetime);
        return id;
    }

    // Called under mutex_. A claim holds a second reference through the last write.
    auto FileDownloads::makeRoom(std::int64_t owner) -> bool
    {
        auto oldest = entries_.end(), own = oldest;
        std::size_t user{}, total{};
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
        {
            const auto& entry = it->second;
            if (!entry.last_use_)
                continue;
            const bool same = entry.ticket_->identity_.owner_ == owner;
            ++total;
            if (same)
                ++user;
            if (entry.ticket_.use_count() != 1)
                continue;
            if (oldest == entries_.end() || entry.last_use_ < oldest->second.last_use_)
                oldest = it;
            if (same && (own == entries_.end() || entry.last_use_ < own->second.last_use_))
                own = it;
        }
        if (user < 16 && total < 256)
            return true;
        auto victim = user >= 16 ? own : oldest;
        if (victim == entries_.end())
            return false;
        entries_.erase(victim);
        return true;
    }

    auto FileDownloads::claim(std::string_view id, std::int64_t owner, std::string_view authority,
                              bool range) -> std::expected<FileClaim, boost::beast::http::status>
    {
        using enum boost::beast::http::status;
        const std::lock_guard lock(mutex_);
        auto it = entries_.find(id);
        const auto now = Clock::now();
        if (it == entries_.end() || drain_.stop_requested() || it->second.timer_.expiry() <= now ||
            !it->second.ticket_->identity_.matches(owner, authority))
            return std::unexpected(gone);
        auto& item = it->second;
        const bool first = !item.last_use_;
        if (first)
        {
            if (!makeRoom(owner))
                return std::unexpected(too_many_requests);
            expire(it->first, item, now + retention);
        }
        else
        {
            if (!range)
                return std::unexpected(gone);
            if (!item.ticket_->ready_.load())
                return std::unexpected(conflict);
        }
        item.last_use_ = now;
        return FileClaim{item.ticket_, first, {}};
    }

    void FileDownloads::erase(std::string_view id)
    {
        const std::lock_guard lock(mutex_);
        if (auto it = entries_.find(id); it != entries_.end())
            entries_.erase(it);
    }
} // namespace netdisk::service::http
