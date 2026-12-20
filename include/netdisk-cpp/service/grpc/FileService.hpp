#pragma once

#include "netdisk/transfer/v1/transfer.pb.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

namespace netdisk::service::grpc
{
    namespace detail
    {
        auto absolutePath(std::string_view text) -> std::filesystem::path;
        auto checkedStatus(const std::filesystem::path& path) -> std::filesystem::file_status;
    } // namespace detail

    auto getFileInfo(std::string_view path) -> ::netdisk::transfer::v1::GetFileInfoResponse;

    // Construct and advance on a file worker. A single RPC owns the cursor.
    class FileListing
    {
        public:
            explicit FileListing(std::string_view path);
            FileListing(const FileListing&) = delete;
            auto operator=(const FileListing&) -> FileListing& = delete;

            [[nodiscard]] auto done() const noexcept -> bool;
            auto next(std::stop_token stop) -> ::netdisk::transfer::v1::ListFilesResponse;

        private:
            std::vector<std::filesystem::path> paths_;
            std::size_t index_{};
            std::filesystem::directory_iterator directory_;
            std::optional<::netdisk::transfer::v1::FileInfo> pending_;
    };
} // namespace netdisk::service::grpc
