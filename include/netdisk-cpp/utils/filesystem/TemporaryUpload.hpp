#pragma once

#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <filesystem>
#include <mutex>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/stream_file.hpp>

namespace netdisk::utils::filesystem
{
    auto publicationMutex() -> std::mutex&;
    // Caller holds publicationMutex across conflict checks and publication.
    auto publishUpload(std::filesystem::path& stage, const std::filesystem::path& target,
                       bool confirmed) -> bool;
    auto validUploadFileName(const std::filesystem::path& name) -> bool;

    // Stage beside the target. An uncommitted file is removed on destruction.
    class TemporaryUpload
    {
            std::filesystem::path path_;
            boost::asio::stream_file file_;

        public:
            TemporaryUpload(const std::filesystem::path& directory,
                            const boost::asio::any_io_executor& executor);
            TemporaryUpload(const TemporaryUpload&) = delete;
            auto operator=(const TemporaryUpload&) -> TemporaryUpload& = delete;
            TemporaryUpload(TemporaryUpload&&) = delete;
            auto operator=(TemporaryUpload&&) -> TemporaryUpload& = delete;
            ~TemporaryUpload();
            auto file() -> boost::asio::stream_file& { return file_; }
            // False means another regular file won a no-replace publication.
            auto publish(const std::filesystem::path& target, bool confirmed) -> bool;
    };
} // namespace netdisk::utils::filesystem
