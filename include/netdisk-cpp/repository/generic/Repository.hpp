#pragma once

#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/generic/UploadRepository.hpp"
#include "netdisk-cpp/repository/generic/UserRepository.hpp"

namespace netdisk::repository
{
    struct TransferStoreOptions
    {
            bool resumable_{};
            bool persistent_receipts_{};
    };

    struct TransferStores
    {
            UploadStore uploads_;
            ArchiveReceiptStore receipts_;
    };

    auto openUserStore(std::string_view path) -> UserStore;
    auto openTransferStores(const UserStore& users, TransferStoreOptions options) -> TransferStores;
} // namespace netdisk::repository
