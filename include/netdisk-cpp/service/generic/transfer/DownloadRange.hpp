#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace netdisk::service::transfer
{
    inline auto parseNumber(std::string_view value) -> std::optional<std::uint64_t>
    {
        return utils::string::parseUint64(value);
    }

    inline auto selectRange(std::string_view range, std::uint64_t size) -> std::optional<FileRange>
    {
        if (range.empty())
            return FileRange{.offset_ = 0, .count_ = size};
        if (!range.starts_with("bytes=") || (size == 0u))
            return {};
        range.remove_prefix(6);
        auto dash = range.find('-');
        if (dash == std::string_view::npos)
            return {};
        auto first = range.substr(0, dash);
        auto last = range.substr(dash + 1);
        if (first.empty())
        {
            const auto suffix = parseNumber(last);
            if (!suffix || ((*suffix) == 0u))
                return {};
            return selectSuffix(size, *suffix);
        }
        const auto start = parseNumber(first);
        const auto end = last.empty() ? std::optional(size - 1) : parseNumber(last);
        if (!start || !end)
            return {};
        return selectBytes(size, *start, *end);
    }
} // namespace netdisk::service::transfer
