#pragma once

#include <cstdint>
#include <string>

namespace netdisk::repository
{
    struct ArchiveReceipt
    {
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string digest_;
            auto operator==(const ArchiveReceipt&) const -> bool = default;
    };
} // namespace netdisk::repository
