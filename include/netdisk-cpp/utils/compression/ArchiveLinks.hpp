#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace netdisk::utils::compression
{
    enum class ArchiveLinks : std::uint8_t
    {
        off,
        strict,
        copy
    };
    struct ArchiveLinkStats
    {
            std::uint64_t symbolic_{}, hard_{}, copied_symbolic_{}, copied_hard_{}, copied_bytes_{};
            auto operator==(const ArchiveLinkStats&) const -> bool = default;
            auto valid() const -> bool
            {
                return symbolic_ <= 1000000 && hard_ <= 1000000 - symbolic_ &&
                       copied_symbolic_ <= symbolic_ && copied_hard_ <= hard_ &&
                       copied_bytes_ <= (1ULL << 40) &&
                       (!copied_bytes_ || copied_symbolic_ || copied_hard_);
            }
    };
    inline constexpr std::uint32_t max_link_depth = 32;
    inline constexpr std::array<std::string_view, 10> link_methods{
        "tar", "gzip", "bzip2", "xz", "zstd", "lz4", "lzma", "lzip", "lzop", "compress"};
    constexpr auto supportsLinks(std::string_view method) -> bool
    {
        for (auto name : link_methods)
            if (method == name)
                return true;
        return false;
    }
} // namespace netdisk::utils::compression
