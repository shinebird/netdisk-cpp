#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace netdisk::utils::ssl
{
    void validateHelloLimit(std::size_t limit);
    // Incremental input: transport boundaries need not coincide with TLS records.
    class HelloRecords
    {
            std::size_t limit_{}, remaining_{};
            std::vector<std::uint8_t> pending_;

        public:
            explicit HelloRecords(std::size_t limit) : limit_(limit) { validateHelloLimit(limit); }
            auto active() const noexcept -> bool { return limit_ != 0; }
            auto feed(std::span<const std::uint8_t> bytes) -> std::vector<std::uint8_t>;
    };
} // namespace netdisk::utils::ssl
