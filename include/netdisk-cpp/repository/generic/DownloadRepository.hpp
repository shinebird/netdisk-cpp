#pragma once

#include <cstdint>
#include <string>

namespace netdisk::repository
{
    struct DownloadRecord
    {
            std::string task_, server_, username_, protocol_, remote_, target_, identity_, version_,
                prefix_, expected_, digest_, state_;
            std::uint64_t size_{}, confirmed_{};
            std::uint16_t grpc_port_{};
            bool overwrite_{};
    };
} // namespace netdisk::repository
