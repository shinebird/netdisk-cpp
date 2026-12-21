#include "netdisk-cpp/service/http/ArchiveTickets.hpp"

#include <array>
#include <iterator>
#include <stdexcept>
#include <utility>

#include <boost/algorithm/hex.hpp>

#include <openssl/rand.h>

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

    auto ArchiveTickets::issue(ArchiveTicket ticket) -> std::optional<std::string>
    {
        if (ticket.request_.size() > request_limit)
            return {};
        std::array<unsigned char, 16> random{};
        if (RAND_bytes(random.data(), random.size()) != 1)
            throw std::runtime_error("Unable to generate download identifier");
        std::string id;
        boost::algorithm::hex_lower(random, std::back_inserter(id));

        const std::lock_guard lock(mutex_);
        if (drain_.stop_requested())
            return {};
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(pending_,
                      [now](const auto& pair) { return pair.second.timer_.expiry() <= now; });
        std::size_t bytes = ticket.request_.size();
        std::size_t count{};
        for (const auto& [key, item] : pending_)
        {
            bytes += item.ticket_.request_.size();
            if (item.ticket_.owner_ == ticket.owner_)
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
        if (it == pending_.end() || drain_.stop_requested() || it->second.ticket_.owner_ != owner ||
            it->second.ticket_.authority_ != authority)
            return {};
        auto item = pending_.extract(it);
        if (item.mapped().timer_.expiry() <= std::chrono::steady_clock::now())
            return {};
        return std::move(item.mapped().ticket_);
    }
} // namespace netdisk::service::http
