#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"
#include "netdisk-cpp/utils/filesystem/ListRoots.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <string>
#include <system_error>

#include <oneapi/tbb/parallel_for.h>

namespace netdisk::service::http
{
    auto getShareableFiles(const std::expected<std::filesystem::path, std::string>& path)
        -> std::vector<data::ShareableFile>
    {
        std::vector<data::ShareableFile> result;
        if (path)
        {
            if (utils::filesystem::reservedUploadPath(*path))
                return result;
            const auto file_status = std::filesystem::status(path.value());
            if (std::filesystem::exists(file_status))
            {
                if (file_status.type() == std::filesystem::file_type::regular)
                {
                    result.emplace_back(path.value());
                }
                if (file_status.type() == std::filesystem::file_type::directory)
                {
                    std::vector<std::filesystem::directory_entry> entries;
                    for (const auto& entry : std::filesystem::directory_iterator(
                             path.value(),
                             std::filesystem::directory_options::follow_directory_symlink |
                                 std::filesystem::directory_options::skip_permission_denied))
                    {
                        if (!utils::filesystem::reservedUploadPath(entry.path()))
                            entries.push_back(entry);
                    }
                    result.resize(entries.size());
                    oneapi::tbb::parallel_for(
                        std::size_t{0}, entries.size(), [&](std::size_t index) -> void
                        { result.at(index) = data::ShareableFile(entries.at(index)); });
                }
            }
        }
        else
        {
            if (path.error() == "root")
            {
                auto root_paths = utils::filesystem::listRoots();
                result.resize(root_paths.size());
                oneapi::tbb::parallel_for(
                    std::size_t{0}, root_paths.size(), [&](std::size_t index) -> void
                    { result.at(index) = data::ShareableFile(root_paths.at(index)); });
            }
        }
        return result;
    }

    auto checkFileExists(const std::filesystem::path& path) -> bool
    {
        std::error_code error_code;
        const auto result = std::filesystem::exists(path, error_code);
        return result && !utils::filesystem::reservedUploadPath(path) && (!error_code) &&
               utils::filesystem::isRegularFile(path).value_or(false);
    }

    auto batchDownloadLinks(const std::filesystem::path& file_path, std::string_view username,
                            std::string_view token, std::string_view domain, std::uint16_t port)
        -> std::vector<std::string>
    {
        std::vector<std::filesystem::path> paths;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 file_path, std::filesystem::directory_options::follow_directory_symlink |
                                std::filesystem::directory_options::skip_permission_denied))
        {
            if (!utils::filesystem::reservedUploadPath(entry.path()))
                paths.emplace_back(entry.path());
        }
        std::vector<std::string> result;
        result.resize(paths.size() + 1);
        oneapi::tbb::parallel_for(
            std::size_t{0}, paths.size(),
            [&](std::size_t index) -> void
            {
                const auto& path = paths.at(index);
                result.at(index) = std::format(
                    "https://{}:{}/service/file/download?token={}&username={}&path={}&alias={}{}",
                    domain, port, token, username,
                    utils::url::encodeBase64(std::bit_cast<char*>(path.generic_u8string().data()))
                        .value_or(""),
                    index + 1, std::bit_cast<char*>(path.extension().generic_u8string().data()));
            });
        result.back() = std::format(
            "https://{}:{}/service/file/"
            "batchDownload?token={}&username={}&path={}&domain={}&movePath=true",
            domain, port, token, username,
            utils::url::encodeBase64(std::bit_cast<char*>(file_path.generic_u8string().data()))
                .value_or(""),
            utils::url::encodeBase64(domain).value_or(""));

        return result;
    }

    auto moveFileCmd(const std::vector<std::filesystem::path>& paths,
                     const std::flat_set<std::filesystem::path>& dirs) -> std::vector<std::string>
    {
        std::vector<std::string> result;
        result.resize(paths.size() + dirs.size());
        oneapi::tbb::parallel_for(
            std::size_t{0}, dirs.size(),
            [&](std::size_t index) -> void
            {
                const auto& path = *std::next(dirs.begin(), static_cast<std::ptrdiff_t>(index));
                result.at(index) =
                    std::format(R"(New-Item '{}' -ItemType Directory)",
                                std::bit_cast<char*>(path.generic_u8string().data()));
            });
        oneapi::tbb::parallel_for(
            std::size_t{0}, paths.size(),
            [&](std::size_t index) -> void
            {
                const auto& path = paths.at(index);
                result.at(dirs.size() + index) =
                    std::format(R"(Move-Item '{}{}' '{}')", index + 1,
                                std::bit_cast<char*>(path.extension().generic_u8string().data()),
                                std::bit_cast<char*>(path.generic_u8string().data()));
            });
        return result;
    }

    auto pathMapping(const std::filesystem::path& file_path, const std::filesystem::path& path,
                     std::vector<std::filesystem::path>& paths,
                     std::flat_set<std::filesystem::path>& dirs) -> void
    {
        dirs.emplace(std::filesystem::relative(file_path, path).parent_path());
        if (!utils::filesystem::isDirectory(file_path).value_or(false))
        {
            paths.emplace_back(std::filesystem::relative(file_path, path));
            return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(
                 file_path, std::filesystem::directory_options::follow_directory_symlink |
                                std::filesystem::directory_options::skip_permission_denied))
        {
            if (!utils::filesystem::reservedUploadPath(entry.path()))
                pathMapping(entry.path(), path, paths, dirs);
        }
        dirs.erase("");
    }
} // namespace netdisk::service::http
