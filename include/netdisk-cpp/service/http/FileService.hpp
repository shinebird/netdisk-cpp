#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <expected>
#include <filesystem>
#include <flat_set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <boost/cobalt/task.hpp>

#include <boost/beast/http/status.hpp>

namespace netdisk::service::transfer
{
    struct ArchiveRequest;
    enum class ArchiveError;
} // namespace netdisk::service::transfer

namespace netdisk::core::http
{
    class Connection;
}

namespace netdisk::service::http
{
    auto getShareableFiles(const std::expected<std::filesystem::path, std::string>& path)
        -> std::vector<data::ShareableFile>;

    auto checkFileExists(const std::filesystem::path& path) -> bool;

    auto batchDownloadLinks(const std::filesystem::path& file_path, std::string_view username,
                            std::string_view token, std::string_view domain, std::uint16_t port)
        -> std::vector<std::string>;

    auto moveFileCmd(const std::vector<std::filesystem::path>& paths,
                     const std::flat_set<std::filesystem::path>& dirs) -> std::vector<std::string>;

    auto pathMapping(const std::filesystem::path& file_path, const std::filesystem::path& path,
                     std::vector<std::filesystem::path>& paths,
                     std::flat_set<std::filesystem::path>& dirs) -> void;

    struct DownloadOptions
    {
            std::variant<std::filesystem::path, std::vector<std::filesystem::path>> source_;
            std::string alias_;
            bool versioned_{};
            std::string if_version_;
            const utils::compression::ArchiveProfile* profile_{};
            int level_{};
    };
    struct FileClaim;
    auto archiveStatus(transfer::ArchiveError error) -> boost::beast::http::status;
    auto downloadArchive(const transfer::ArchiveRequest& request,
                         core::http::Connection& connection, core::http::Config& config,
                         std::string clear_cookie = {}) -> boost::cobalt::task<void>;
    auto downloadFile(const DownloadOptions& options, core::http::Connection& connection,
                      core::http::Config& config, const FileClaim* claim = nullptr)
        -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
