#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

#include <boost/asio/random_access_file.hpp>

namespace netdisk::service::transfer
{
    struct FileSnapshot
    {
            std::uint64_t size_{};
            std::string version_;
    };
    // A version identifies metadata on the open handle, not a content digest.
    auto snapshot(boost::asio::random_access_file& file) -> FileSnapshot;

    struct FileRange
    {
            std::uint64_t offset_, count_;
    };

    inline auto selectBytes(std::uint64_t size, std::uint64_t first,
                            std::optional<std::uint64_t> last) -> std::optional<FileRange>
    {
        if (first >= size || (last && *last < first))
            return {};
        return FileRange{first, std::min(last.value_or(size - 1), size - 1) - first + 1};
    }

    inline auto selectSuffix(std::uint64_t size, std::uint64_t suffix) -> std::optional<FileRange>
    {
        if (!size || !suffix)
            return {};
        const auto count = std::min(size, suffix);
        return FileRange{size - count, count};
    }
} // namespace netdisk::service::transfer
