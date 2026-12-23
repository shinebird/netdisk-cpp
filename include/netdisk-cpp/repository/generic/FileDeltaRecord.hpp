#pragma once

#include <cstdint>
#include <string>

namespace netdisk::repository
{
    struct FileDeltaRecord
    {
            bool enabled_{}, fallback_{};
            std::uint64_t reused_{}, literal_{}, signatures_{};
            std::string basis_, digest_;
    };
} // namespace netdisk::repository
