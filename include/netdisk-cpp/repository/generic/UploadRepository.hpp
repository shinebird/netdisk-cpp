#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace netdisk::repository
{
    struct UploadRecord
    {
            std::string id_, request_, directory_, name_, expected_, prefix_, identity_, stamp_,
                original_, state_;
            std::int64_t owner_{}, created_{}, expires_{}, committed_{};
            std::uint64_t size_{}, offset_{}, generation_{};
            bool confirmed_{};
            std::string digest_;
            // Only populated while a worker is replaying the persisted prefix.
            std::uint64_t verified_{};
    };

    struct UploadPage
    {
            std::vector<UploadRecord> items_;
            std::string next_;
    };
} // namespace netdisk::repository
