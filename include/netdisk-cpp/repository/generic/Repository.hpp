#pragma once

#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/repository/generic/TransferTaskRepository.hpp"
#include "netdisk-cpp/repository/generic/UploadRepository.hpp"
#include "netdisk-cpp/repository/generic/UserRepository.hpp"

#include <filesystem>

namespace netdisk::repository
{
    struct TransferStoreOptions
    {
            bool resumable_{};
            bool persistent_receipts_{};
            bool persistent_tasks_{};
            bool resume_archives_{};
    };

    struct TransferStores
    {
            UploadStore uploads_;
            ArchiveReceiptStore receipts_;
            TransferTaskStore tasks_;
            ArchiveResumeStore archive_resume_;
    };

    auto openArchiveStore(const std::filesystem::path& directory) -> ArchiveResumeStore;
    auto memoryArchiveStore() -> ArchiveResumeStore;
    auto openUserStore(std::string_view path) -> UserStore;
    auto openTransferStores(const UserStore& users, TransferStoreOptions options) -> TransferStores;
} // namespace netdisk::repository
