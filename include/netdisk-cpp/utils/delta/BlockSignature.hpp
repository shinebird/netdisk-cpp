#pragma once

#include <cstdint>
#include <cstdio>
#include <stop_token>
#include <string>

namespace netdisk::utils::delta
{
    inline constexpr std::uint64_t min_size = 4ULL << 20, max_size = 64ULL << 30;
    inline constexpr std::size_t signature_bytes = 36, page_blocks = 4096;
    auto blockSize(std::uint64_t size) -> std::size_t;
    void seek(std::FILE*, std::uint64_t offset);
    auto signatures(std::FILE*, std::uint64_t size, std::size_t first, std::stop_token stop)
        -> std::string;
} // namespace netdisk::utils::delta
