#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <chrono>
#include <map>
#include <mutex>
#include <utility>

#include <boost/cobalt/task.hpp>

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
            repository::ArchiveReceiptStore store_;
            auto get(std::int64_t owner, const std::string& id) -> ArchiveStatus;

        public:
            bool cross_{};
            void initialize(repository::ArchiveReceiptStore store);
            auto persistent() const -> bool { return static_cast<bool>(store_); }
            void cleanup();
            class Claim
            {
                    ArchiveReceiptService& service_;
                    std::int64_t owner_;
                    Entry* entry_{};
                    std::optional<repository::ArchiveReceiptRecord> record_;
                    void finish(ReceiptState state, std::uint64_t published);

                public:
                    Claim(ArchiveReceiptService& service, std::int64_t owner, const std::string& id,
                          std::string fingerprint);
                    Claim(const Claim&) = delete;
                    auto operator=(const Claim&) -> Claim& = delete;
                    ~Claim();
                    void beginReceiving();
                    void failReceiving() noexcept;
                    void publishing(const ArchiveReceipt& receipt);
                    void commit();
                    void fail(std::uint64_t published);
            };
            auto query(core::work::WorkManager& workers, std::int64_t owner, std::string id,
                       std::stop_token stop) -> boost::cobalt::task<ArchiveStatus>;
    };
} // namespace netdisk::service::transfer
