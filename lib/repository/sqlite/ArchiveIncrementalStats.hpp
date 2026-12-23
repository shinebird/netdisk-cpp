#pragma once

#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"

#include <stdexcept>

#include <SQLiteCpp/Column.h>
#include <SQLiteCpp/Statement.h>

namespace netdisk::repository::sqlite
{
    inline void bindIncremental(SQLite::Statement& q, int index,
                                const utils::compression::ArchiveIncrementalStats& s)
    {
        if (!s.valid())
            throw std::runtime_error("Invalid incremental counts");
        for (auto n : {s.selected_.files_, s.selected_.bytes_, s.source_read_})
            q.bind(index++, static_cast<std::int64_t>(n));
        q.bind(index, s.plan_digest_.data(), 32);
    }
    inline auto readIncremental(SQLite::Statement& q, int index, std::uint64_t files,
                                std::uint64_t bytes) -> utils::compression::ArchiveIncrementalStats
    {
        const auto next = [&]
        { return static_cast<std::uint64_t>(q.getColumn(index++).getInt64()); };
        utils::compression::ArchiveIncrementalStats s;
        s.selected_ = {next(), next()};
        s.transferred_ = {files, bytes};
        s.reused_ = {s.selected_.files_ - files, s.selected_.bytes_ - bytes};
        s.source_read_ = s.destination_read_ = next();
        s.plan_digest_ = q.getColumn(index).getString();
        if (!s.valid())
            throw std::runtime_error("Invalid incremental counts");
        return s;
    }
} // namespace netdisk::repository::sqlite
