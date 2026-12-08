#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace netdisk::service::http::detail
{
    struct FileRange
    {
            std::uint64_t offset_;
            std::uint64_t count_;
    };

    inline auto parseNumber(std::string_view value) -> std::optional<std::uint64_t>
    {
        if (value.empty())
        {
            return {};
        }
        std::uint64_t number;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
        if (error != std::errc{} || end != value.data() + value.size())
        {
            return {};
        }
        return number;
    }

    inline auto selectRange(std::string_view range, std::uint64_t size) -> std::optional<FileRange>
    {
        if (range.empty())
        {
            return FileRange{.offset_ = 0, .count_ = size};
        }
        if (!range.starts_with("bytes=") || (size == 0u))
        {
            return {};
        }
        range.remove_prefix(6);
        auto dash = range.find('-');
        if (dash == std::string_view::npos)
        {
            return {};
        }
        auto first = range.substr(0, dash);
        auto last = range.substr(dash + 1);
        if (first.empty())
        {
            const auto suffix = parseNumber(last);
            if (!suffix || ((*suffix) == 0u))
            {
                return {};
            }
            auto count = std::min(*suffix, size);
            return FileRange{.offset_ = size - count, .count_ = count};
        }
        const auto start = parseNumber(first);
        const auto end = last.empty() ? std::optional(size - 1) : parseNumber(last);
        if (!start || !end || *start >= size || *end < *start)
        {
            return {};
        }
        return FileRange{.offset_ = *start, .count_ = std::min(*end, size - 1) - *start + 1};
    }

} // namespace netdisk::service::http::detail
