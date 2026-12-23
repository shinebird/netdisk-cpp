#pragma once

#include <cstdint>
#include <cstdio>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace netdisk::utils::delta
{
    inline constexpr std::size_t max_instructions = 131072;
    // Literal offsets are implicit on the wire and refer to the source in memory.
    struct Instruction
    {
            bool copy_{};
            std::uint64_t offset_{}, length_{};
    };
    struct DeltaPlan
    {
            std::uint64_t base_size_{}, size_{}, literal_{}, blocks_{};
            std::string digest_;
            std::vector<Instruction> ops_;
            auto encode() const -> std::string;
            auto beneficial() const -> bool;
    };
    auto decode(std::string_view data, std::uint64_t base, std::uint64_t size) -> DeltaPlan;
    auto match(std::FILE*, std::uint64_t size, std::uint64_t base, std::string_view signatures,
               std::stop_token stop, std::string* reason = nullptr,
               std::uint64_t* scanned = nullptr) -> DeltaPlan;
} // namespace netdisk::utils::delta
