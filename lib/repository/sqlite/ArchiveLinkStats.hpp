#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <stdexcept>

#include <SQLiteCpp/Column.h>
#include <SQLiteCpp/Statement.h>

namespace netdisk::repository::sqlite
{
    inline void bindLinks(SQLite::Statement& q, int index,
                          const utils::compression::ArchiveLinkStats& s)
    {
        if (!s.valid())
            throw std::runtime_error("Invalid archive link statistics");
        for (auto n : {s.symbolic_, s.hard_, s.copied_symbolic_, s.copied_hard_, s.copied_bytes_})
            q.bind(index++, static_cast<std::int64_t>(n));
    }
    inline auto readLinks(SQLite::Statement& q, int index) -> utils::compression::ArchiveLinkStats
    {
        const auto next = [&]
        { return static_cast<std::uint64_t>(q.getColumn(index++).getInt64()); };
        utils::compression::ArchiveLinkStats s{next(), next(), next(), next(), next()};
        if (!s.valid())
            throw std::runtime_error("Invalid archive link statistics");
        return s;
    }
} // namespace netdisk::repository::sqlite
