#pragma once

#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

#include <memory>

namespace netdisk::repository::sqlite
{
    class ArchiveReceiptRepository
    {
            std::shared_ptr<UploadDatabase> database_;

        public:
            explicit ArchiveReceiptRepository(std::shared_ptr<UploadDatabase> database);
            auto capabilities() const noexcept -> StoreCapabilities { return {true, false}; }
            auto find(std::int64_t owner, const std::string& id, std::int64_t now)
                -> std::optional<ArchiveReceiptRecord>;
            // Atomically reserves the ID, returning the original fingerprint on conflict.
            auto insert(const ArchiveReceiptRecord& record) -> std::optional<std::string>;
            void save(const ArchiveReceiptRecord& record, const std::string& previous);
            void recover(std::int64_t now, std::int64_t expires);
            void purge(std::int64_t now);
    };
} // namespace netdisk::repository::sqlite
