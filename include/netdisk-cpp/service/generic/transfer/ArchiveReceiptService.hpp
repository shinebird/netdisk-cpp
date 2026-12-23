#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    class ArchiveReceiptService
    {
            repository::ArchiveReceiptStore store_;
            auto get(std::int64_t owner, const std::string& id) -> ArchiveStatus;

        public:
            bool cross_{};
            void initialize(repository::ArchiveReceiptStore store);
            auto persistent() const -> bool { return store_->capabilities().persistent_; }
            void cleanup();
            class Claim
            {
                    ArchiveReceiptService& service_;
                    repository::ArchiveReceiptRecord record_;
                    bool registered_{};
                    void finish(ReceiptState state, std::uint64_t published);

                public:
                    Claim(ArchiveReceiptService& service, std::int64_t owner, const std::string& id,
                          std::string fingerprint);
                    Claim(const Claim&) = delete;
                    auto operator=(const Claim&) -> Claim& = delete;
                    ~Claim();
                    void beginReceiving();
                    void failReceiving(std::string_view error = {}) noexcept;
                    void publishing(const ArchiveReceipt& receipt);
                    void commit();
                    void fail(std::uint64_t published, std::string_view error = {});
            };
            auto query(core::work::WorkManager& workers, std::int64_t owner, std::string id,
                       std::stop_token stop) -> boost::cobalt::task<ArchiveStatus>;
    };
} // namespace netdisk::service::transfer
