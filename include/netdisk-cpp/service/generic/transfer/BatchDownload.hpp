#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"

#include <filesystem>
#include <functional>
#include <string_view>
#include <vector>

namespace netdisk::service::transfer
{
    struct BatchDownloadFile
    {
            std::string relative_path_, alias_;
            FileSnapshot snapshot_;
    };

    struct BatchDownloadManifest
    {
            std::filesystem::path root_;
            std::vector<BatchDownloadFile> files_;
            std::vector<std::string> directories_;
            std::uint64_t total_bytes_{};
            std::size_t budget_{};
    };

    inline constexpr std::size_t batch_bytes = 16U * 1024U * 1024U;
    inline constexpr std::string_view restore_name = "move_path.ps1";

    // The legacy exporter only needs the ordered names.
    auto buildBatch(const std::filesystem::path& root, boost::asio::random_access_file* file,
                    const std::function<void()>& check) -> BatchDownloadManifest;
    void checkBatchPath(const std::filesystem::path& path);
} // namespace netdisk::service::transfer
