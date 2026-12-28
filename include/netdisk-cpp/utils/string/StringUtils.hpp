#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace netdisk::utils::string
{
    constexpr auto toLowerAsciiChar(char ch) noexcept -> char
    {
        const auto uc = static_cast<unsigned char>(ch);
        return (uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc + 0x20U) : ch;
    }

    constexpr auto toUpperAsciiChar(char ch) noexcept -> char
    {
        const auto uc = static_cast<unsigned char>(ch);
        return (uc >= 'a' && uc <= 'z') ? static_cast<char>(uc - 0x20U) : ch;
    }

    struct Hash
    {
            using is_transparent = void; // Enables heterogeneous operations.

            auto operator()(std::string_view sv) const -> std::size_t
            {
                std::hash<std::string_view> hasher;
                return hasher(sv);
            }
    };

    struct CaseInsensitiveCompare
    {
            using is_transparent = void; // Enables heterogeneous operations.

            auto operator()(std::string_view lhs, std::string_view rhs) const -> bool
            {
                return std::ranges::lexicographical_compare(
                    lhs, rhs,
                    [](char l, char r) { return toLowerAsciiChar(l) < toLowerAsciiChar(r); });
            }
    };

    auto joinWithNewline(const std::vector<std::string>& lines) -> std::string;

    auto isAscii(std::string_view str) -> bool;

    auto toLowerAscii(std::string_view str) -> std::string;
    auto toLowerAsciiInPlace(std::string& str) noexcept -> void;
    auto toUpperAscii(std::string_view str) -> std::string;
    // Trims leading and trailing HTTP optional whitespace (' ' and '\t').
    auto trimAsciiOws(std::string_view str) noexcept -> std::string_view;
    auto iequalsAscii(std::string_view lhs, std::string_view rhs) noexcept -> bool;
    auto parseUint64(std::string_view str) noexcept -> std::optional<std::uint64_t>;
} // namespace netdisk::utils::string
