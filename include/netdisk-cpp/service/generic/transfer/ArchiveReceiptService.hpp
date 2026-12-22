#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <chrono>
#include <map>
#include <mutex>
#include <utility>

namespace netdisk::service::transfer
{
    class ArchiveReceiptService
    {
            using Clock = std::chrono::steady_clock;
            struct Entry
            {
                    ArchiveStatus status_;
                    std::string fingerprint_;
                    Clock::time_point ended_{};
            };
            using Key = std::pair<std::int64_t, std::string>;
            std::map<Key, Entry> entries_;
            std::mutex mutex_;
            void prune(std::int64_t owner);

        public:
            bool cross_{};
            class Claim
            {
                    ArchiveReceiptService& service_;
                    std::int64_t owner_;
                    Entry* entry_{};
                    void finish(ReceiptState state, std::uint64_t published) noexcept;

                public:
                    Claim(ArchiveReceiptService& service, std::int64_t owner, const std::string& id,
                          std::string fingerprint);
                    Claim(const Claim&) = delete;
                    auto operator=(const Claim&) -> Claim& = delete;
                    ~Claim();
                    void publishing(const ArchiveReceipt& receipt);
                    void commit() noexcept;
                    void fail(std::uint64_t published) noexcept;
            };
            auto get(std::int64_t owner, const std::string& id) -> ArchiveStatus;
    };
} // namespace netdisk::service::transfer
