#include "netdisk-cpp/repository/memory/ArchiveReceiptRepository.hpp"

#include <stdexcept>

namespace netdisk::repository::memory
{
    void ArchiveReceiptRepository::expire()
    {
        const auto now = now_();
        std::erase_if(entries_, [&](const auto& item)
                      { return item.second.sequence_ && item.second.expires_ <= now; });
    }

    // Only the newly finished record can push a limit over its bound.
    void ArchiveReceiptRepository::trim(std::int64_t owner)
    {
        auto oldest = entries_.end(), personal = entries_.end();
        std::size_t total{}, count{};
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
        {
            const auto order = it->second.sequence_;
            if (!order)
                continue;
            ++total;
            if (oldest == entries_.end() || order < oldest->second.sequence_)
                oldest = it;
            if (it->first.first == owner)
            {
                ++count;
                if (personal == entries_.end() || order < personal->second.sequence_)
                    personal = it;
            }
        }
        if (count > archive_owner_limit)
            entries_.erase(personal);
        else if (total > archive_total_limit)
            entries_.erase(oldest);
    }

    auto ArchiveReceiptRepository::find(std::int64_t owner, const std::string& id, std::int64_t)
        -> std::optional<ArchiveReceiptRecord>
    {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find({owner, id});
        if (it == entries_.end())
            return {};
        if (it->second.sequence_ && it->second.expires_ <= now_())
        {
            entries_.erase(it);
            return {};
        }
        auto row = it->second.record_;
        row.fingerprint_.clear();
        row.expires_ = 0;
        return row;
    }

    auto ArchiveReceiptRepository::insert(const ArchiveReceiptRecord& r)
        -> std::optional<std::string>
    {
        std::lock_guard lock(mutex_);
        expire();
        auto [it, added] = entries_.try_emplace(Key{r.owner_, r.id_}, Entry{r});
        if (!added)
            return it->second.record_.fingerprint_;
        return {};
    }

    void ArchiveReceiptRepository::save(const ArchiveReceiptRecord& r, const std::string& previous)
    {
        auto next = r;
        // Only a confirmed publication can be returned as a successful receipt.
        if (r.state_ != "COMMITTED")
        {
            next.digest_.clear();
            next.size_ = next.extracted_ = next.files_ = next.directories_ = 0;
        }
        std::lock_guard lock(mutex_);
        auto it = entries_.find({r.owner_, r.id_});
        if (it == entries_.end() || it->second.record_.state_ != previous || it->second.sequence_)
            throw std::runtime_error("Stale archive receipt");
        auto& entry = it->second;
        next.fingerprint_ = std::move(entry.record_.fingerprint_);
        entry.record_ = std::move(next);
        if (r.finished_)
        {
            entry.expires_ = now_() + std::chrono::milliseconds(r.expires_ - r.finished_);
            entry.sequence_ = ++sequence_;
            expire();
            trim(r.owner_);
        }
    }

    void ArchiveReceiptRepository::purge(std::int64_t)
    {
        std::lock_guard lock(mutex_);
        expire();
    }
} // namespace netdisk::repository::memory
