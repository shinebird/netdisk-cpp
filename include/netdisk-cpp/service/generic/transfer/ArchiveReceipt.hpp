#pragma once

#include <cstdint>
#include <string>

namespace netdisk::service::transfer
{
    struct ArchiveReceipt
    {
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string digest_;
    };
} // namespace netdisk::service::transfer
