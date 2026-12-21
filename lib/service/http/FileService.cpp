#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"
#include "netdisk-cpp/utils/filesystem/ListRoots.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <system_error>

#include <boost/url.hpp>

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

    auto legacyBatch(const std::filesystem::path& root, std::string_view username,
                     std::string_view token, std::string_view domain, std::uint16_t port, bool move)
        -> std::vector<std::string>
    {
        auto manifest = transfer::buildBatch(root, nullptr, [] {});
        std::vector<std::string> result;
        auto quoted = [](std::string_view name)
        {
            std::string out = "'";
            for (char c : name)
            {
                out += c;
                if (c == '\'')
                    out += c;
            }
            return out + "'";
        };
        if (move)
        {
            for (const auto& dir : manifest.directories_)
                result.push_back("New-Item " + quoted(dir) + " -ItemType Directory");
            for (const auto& f : manifest.files_)
                result.push_back("Move-Item -LiteralPath " + quoted(f.alias_) + " -Destination " +
                                 quoted(f.relative_path_));
            return result;
        }
        auto escape = [](std::string_view value)
        { return boost::urls::encode(value, boost::urls::unreserved_chars); };
        auto encoded = [&](std::string_view value)
        { return escape(utils::url::encodeBase64(value).value()); };
        const auto base = std::format("https://{}:{}/service/file/", domain, port);
        const auto login =
            std::format("?token={}&username={}&path=", escape(token), escape(username));
        for (const auto& f : manifest.files_)
        {
            auto path = transfer::pathText(manifest.root_ / transfer::localPath(f.relative_path_));
            result.push_back(base + "download" + login + encoded(path) + "&alias=" + f.alias_);
        }
        result.push_back(base + "batchDownload" + login + encoded(transfer::pathText(root)) +
                         "&domain=" + encoded(domain) + "&movePath=true");
        return result;
    }
} // namespace netdisk::service::http
