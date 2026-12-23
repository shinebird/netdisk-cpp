#pragma once

#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

#include <optional>
#include <stop_token>
#include <string_view>

namespace netdisk::service::grpc
{
    auto searchOptions(const ::netdisk::transfer::v1::SearchFilesRequest& input)
        -> files::SearchOptions;
    auto searchResponse(files::SearchBatch batch) -> ::netdisk::transfer::v1::SearchFilesResponse;
    auto getFileInfo(const ::netdisk::transfer::v1::GetFileInfoRequest& request)
        -> ::netdisk::transfer::v1::GetFileInfoResponse;

    // Construct and advance on a file worker. A single RPC owns the cursor.
    class FileListing
    {
        public:
            explicit FileListing(std::string_view path, bool inspect);
            FileListing(const FileListing&) = delete;
            auto operator=(const FileListing&) -> FileListing& = delete;

            [[nodiscard]] auto done() const noexcept -> bool;
            auto next(std::stop_token stop) -> ::netdisk::transfer::v1::ListFilesResponse;

        private:
            files::FileListing cursor_;
            std::optional<::netdisk::transfer::v1::FileInfo> pending_;
    };
} // namespace netdisk::service::grpc
