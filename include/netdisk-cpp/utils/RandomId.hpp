#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <stdexcept>

#include <openssl/rand.h>

namespace netdisk::utils
{
    inline auto randomId(std::uint64_t mask) -> std::int64_t
    {
        if (mask == 0 || mask > std::numeric_limits<std::int64_t>::max())
        {
            throw std::invalid_argument("Expected a nonzero positive ID mask");
        }
        for (;;)
        {
            std::array<unsigned char, sizeof(std::uint64_t)> bytes{};
            if (RAND_bytes(bytes.data(), bytes.size()) != 1)
            {
                throw std::runtime_error("Could not generate random ID");
            }
            if (const auto bits = std::bit_cast<std::uint64_t>(bytes) & mask; bits != 0)
            {
                return static_cast<std::int64_t>(bits);
            }
        }
    }
} // namespace netdisk::utils
