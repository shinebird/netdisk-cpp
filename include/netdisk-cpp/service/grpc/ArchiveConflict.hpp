#pragma once
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

#include <optional>
#include <stdexcept>

namespace netdisk::service::grpc::skipwire
{
    namespace pb = ::netdisk::transfer::v1;
    using Stats = utils::compression::ArchiveSkipStats;
    inline void describe(pb::ArchiveSkipStats& out, const Stats& s)
    {
        out.set_files(s.files_);
        out.set_bytes(s.bytes_);
    }
    inline auto stats(const pb::UploadArchiveResponse& in) -> std::optional<Stats>
    {
        if (!in.has_skipped())
            return {};
        Stats result{in.skipped().files(), in.skipped().bytes()};
        if (in.has_links() || !result.valid(in.file_count(), in.extracted_size()))
            throw std::runtime_error("Invalid skip receipt");
        return result;
    }
} // namespace netdisk::service::grpc::skipwire
