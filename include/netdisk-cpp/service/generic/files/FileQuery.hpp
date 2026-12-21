#pragma once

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
    };

    struct FileDetails
    {
            FileInfo file_;
            bool is_regular_file_{};
    };

    auto absolutePath(std::string_view text) -> std::filesystem::path;
    auto checkedStatus(const std::filesystem::path& path) -> std::filesystem::file_status;
    auto getFileInfo(std::string_view path) -> FileDetails;

    // Owned by one request. Construct and advance only on file workers.
    class FileListing
    {
        public:
            explicit FileListing(std::string_view path);
            FileListing(const FileListing&) = delete;
            auto operator=(const FileListing&) -> FileListing& = delete;

            [[nodiscard]] auto done() const noexcept -> bool;
            auto next(std::stop_token stop) -> std::optional<FileInfo>;

        private:
            std::vector<std::filesystem::path> paths_;
            std::size_t index_{};
            std::filesystem::directory_iterator directory_;
    };
} // namespace netdisk::service::files
