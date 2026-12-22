#pragma once

#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"

#include <chrono>
#include <map>
#include <mutex>
#include <utility>

namespace netdisk::repository::memory
{
    class ArchiveReceiptRepository
    {
            using Clock = std::chrono::steady_clock;
            using Key = std::pair<std::int64_t, std::string>;
            struct Entry
            {
                    ArchiveReceiptRecord record_;
                    Clock::time_point expires_{};
                    std::uint64_t sequence_{};
            };

            Clock::time_point (*now_)();
            std::mutex mutex_;
            std::map<Key, Entry> entries_;
            std::uint64_t sequence_{};

            void expire();
            void trim(std::int64_t owner);

        public:
            explicit ArchiveReceiptRepository(Clock::time_point (*now)() = Clock::now) : now_(now)
            {
            }
            auto capabilities() const noexcept -> StoreCapabilities { return {false, true}; }
            auto find(std::int64_t owner, const std::string& id, std::int64_t now)
                -> std::optional<ArchiveReceiptRecord>;
            auto insert(const ArchiveReceiptRecord& record) -> std::optional<std::string>;
            void save(const ArchiveReceiptRecord& record, const std::string& previous);
            void recover(std::int64_t, std::int64_t) noexcept {}
            void purge(std::int64_t now);
    };
} // namespace netdisk::repository::memory
