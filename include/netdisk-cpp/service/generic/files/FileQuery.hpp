#pragma once

#include "netdisk-cpp/utils/filesystem/FileLinks.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace netdisk::service::files
{
    inline constexpr std::size_t max_files = 128;
    inline constexpr std::size_t max_bytes = 256U * 1024U;

    struct FileInfo
    {
            std::string file_name_, absolute_path_;
            std::optional<std::uint64_t> file_size_;
            std::int64_t last_modified_ms_{};
            bool is_directory_{};
            std::optional<utils::filesystem::LinkInfo> link_info_{};
    };

    struct FileDetails
    {
            FileInfo file_;
            bool is_regular_file_{};
            std::optional<bool> same_file_{};
    };

    struct QueryOptions
    {
            bool inspect_links_{};
            std::optional<std::string> same_file_as_{};
    };

    void validateLinks(const FileInfo& file, bool inspect, std::optional<bool> regular = {});
    auto inspectedFile(const std::filesystem::path& path, utils::filesystem::InspectedEntry entry)
        -> FileInfo;
    auto absolutePath(std::string_view text, bool inspect = false) -> std::filesystem::path;
    auto checkedStatus(const std::filesystem::path& path) -> std::filesystem::file_status;
    auto getFileInfo(std::string_view path, const QueryOptions& options = {}) -> FileDetails;

    // Owned by one request. Construct and advance only on file workers.
    class FileListing
    {
        public:
            explicit FileListing(std::string_view path, bool inspect = false);
            FileListing(const FileListing&) = delete;
            auto operator=(const FileListing&) -> FileListing& = delete;

            [[nodiscard]] auto done() const noexcept -> bool;
            auto next(std::stop_token stop) -> std::optional<FileInfo>;

        private:
            std::vector<std::filesystem::path> paths_;
            std::size_t index_{};
            std::filesystem::directory_iterator directory_;
            bool inspect_{};
            std::unique_ptr<utils::filesystem::LinkDirectory> links_;
            std::optional<FileInfo> single_;
    };
} // namespace netdisk::service::files
