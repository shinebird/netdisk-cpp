#pragma once

#include <cstdint>

#include <boost/describe/enum.hpp>

namespace netdisk::utils::compression
{
    enum class CompressMethod : std::uint8_t
    {
        Zip,
        Xz,
        Zstd,
        Tar,
        Gzip,
        Bzip2,
    };
    BOOST_DESCRIBE_ENUM(CompressMethod, Zip, Xz, Zstd, Tar, Gzip, Bzip2)

    enum class CompressOption : std::uint8_t
    {
        Method,
        Level,
        TrackStatus,
        SessionId,
        FileId,
        ReceivedFileClient,
        TransferMode,
        ShowWarningInstantly,
        CurrentFileStream,
        WarningCount,
    };
    BOOST_DESCRIBE_ENUM(CompressOption, Method, Level, TrackStatus, SessionId, FileId,
                        ReceivedFileClient, TransferMode, ShowWarningInstantly, CurrentFileStream,
                        WarningCount)
} // namespace netdisk::utils::compression
