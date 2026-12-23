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
    inline void bindDelta(SQLite::Statement& q, int index,
                          const utils::compression::ArchiveIncrementalStats& s)
    {
        const auto& d = s.delta_.value();
        for (auto n :
             {s.destination_read_, d.patched_files_, d.reused_blocks_, d.reused_bytes_,
              d.literal_bytes_, d.signature_bytes_, d.instruction_bytes_, d.fallback_files_})
            q.bind(index++, static_cast<std::int64_t>(n));
    }
    inline auto readIncremental(SQLite::Statement& q, int index, std::uint64_t files,
                                std::uint64_t bytes, int delta)
        -> utils::compression::ArchiveIncrementalStats
    {
        const auto next = [&]
        { return static_cast<std::uint64_t>(q.getColumn(index++).getInt64()); };
        utils::compression::ArchiveIncrementalStats s;
        s.selected_ = {next(), next()};
        s.transferred_ = {files, bytes};
        s.reused_ = {s.selected_.files_ - files, s.selected_.bytes_ - bytes};
        s.source_read_ = s.destination_read_ = next();
        s.plan_digest_ = q.getColumn(index).getString();
        if (!q.isColumnNull(delta))
        {
            index = delta;
            s.destination_read_ = next();
            s.delta_ = utils::compression::ArchiveDeltaStats{next(), next(), next(), next(),
                                                             next(), next(), next()};
        }
        if (!s.valid())
            throw std::runtime_error("Invalid incremental counts");
        return s;
    }
} // namespace netdisk::repository::sqlite
