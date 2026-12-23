#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <cstdint>
#include <stdexcept>

namespace netdisk::utils::compression
{
    enum class ArchiveConflictPolicy : std::uint8_t
    {
        error,
        overwrite,
        skip
    };

    constexpr auto archiveConflict(bool confirmed, bool skip = false) -> ArchiveConflictPolicy
    {

        if (confirmed && skip)
            throw std::invalid_argument("Cannot skip and overwrite existing files");
        return confirmed ? ArchiveConflictPolicy::overwrite
               : skip    ? ArchiveConflictPolicy::skip
                         : ArchiveConflictPolicy::error;
    }
    constexpr auto validConflictPolicy(ArchiveConflictPolicy policy, ArchiveLinks links) -> bool
    {
        return policy != ArchiveConflictPolicy::skip || links == ArchiveLinks::off;
    }

    struct ArchiveSkipStats
    {
            std::uint64_t files_{}, bytes_{};
            auto operator==(const ArchiveSkipStats&) const -> bool = default;
            auto valid(std::uint64_t files, std::uint64_t bytes) const -> bool
            {
                return files_ <= files && bytes_ <= bytes && (files_ || !bytes_) &&
                       (files_ != files || bytes_ == bytes);
            }
    };
} // namespace netdisk::utils::compression
