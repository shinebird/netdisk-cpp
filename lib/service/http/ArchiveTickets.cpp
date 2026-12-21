#include "netdisk-cpp/service/http/ArchiveTickets.hpp"

#include <stdexcept>
#include <utility>

namespace netdisk::service::http
{
    ArchiveTickets::ArchiveTickets(boost::asio::any_io_executor executor, std::stop_token drain)
        : executor_(std::move(executor)), drain_(drain),
          cleanup_(drain,
                   [this]
                   {
                       const std::lock_guard lock(mutex_);
                       pending_.clear();
                   })
    {
    }

    void ArchiveTickets::revokeSession(std::int64_t owner, std::string_view digest)
    {
        const std::lock_guard lock(mutex_);
        std::erase_if(pending_,
                      [&](const auto& item)
                      {
                          const auto& identity = item.second.ticket_.identity_;
                          return identity.owner_ == owner && identity.session_digest_ == digest;
                      });
    }

    auto ArchiveTickets::issue(ArchiveTicket ticket, std::stop_token logout)
        -> std::optional<std::string>
    {
        if (ticket.request_.size() > request_limit)
            return {};
        const auto id = newDownloadId();

        const std::lock_guard lock(mutex_);
        if (drain_.stop_requested() || !logout.stop_possible() || logout.stop_requested())
            return {};
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(pending_,
                      [now](const auto& pair) { return pair.second.timer_.expiry() <= now; });
        std::size_t bytes = ticket.request_.size();
        std::size_t count{};
        for (const auto& [key, item] : pending_)
        {
            bytes += item.ticket_.request_.size();
            if (item.ticket_.identity_.owner_ == ticket.identity_.owner_)
                ++count;
        }
        if (count >= 4 || pending_.size() >= 64 || bytes > 32 * request_limit)
            return {};

        boost::asio::steady_timer timer(executor_, now + lifetime);
        timer.async_wait(
            [weak = weak_from_this(), id](boost::system::error_code error)
            {
                if (!error)
                {
                    if (auto self = weak.lock())
                    {
                        const std::lock_guard guard(self->mutex_);
                        self->pending_.erase(id);
                    }
                }
            });
        if (!pending_.try_emplace(id, std::move(ticket), std::move(timer)).second)
            throw std::runtime_error("Duplicate download identifier");
        return id;
    }

    auto ArchiveTickets::take(std::string_view id, std::int64_t owner, std::string_view authority)
        -> std::optional<ArchiveTicket>
    {
        const std::lock_guard lock(mutex_);
        auto it = pending_.find(id);
        if (it == pending_.end() || drain_.stop_requested() ||
            !it->second.ticket_.identity_.matches(owner, authority))
            return {};
        auto item = pending_.extract(it);
        if (item.mapped().timer_.expiry() <= std::chrono::steady_clock::now())
            return {};
        return std::move(item.mapped().ticket_);
    }
} // namespace netdisk::service::http
