#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace
    {
        void rejectLink(const fs::path& path)
        {
#ifdef _WIN32
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES)
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
#else
            if (fs::is_symlink(fs::symlink_status(path)))
#endif
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
        }

        auto alias(const fs::path& path, std::size_t index) -> std::string
        {
            auto ext = pathText(path.extension());
            if (ext.size() > 33 ||
                ext.find_first_not_of(
                    ".abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
                    std::string::npos)
                ext = ".bin";
            return std::to_string(index) + ext;
        }
    } // namespace

    void checkBatchPath(const fs::path& path)
    {
        if (!path.is_absolute())
            throw std::invalid_argument("Expected an absolute directory");
        auto current = path.root_path();
        for (const auto& part : path.relative_path())
        {
            if (part.empty() || part == ".")
                continue;
            if (!utils::filesystem::validUploadFileName(part))
                throw std::invalid_argument("Invalid path component");
            current /= part;
            rejectLink(current);
            if (utils::filesystem::reservedUploadPath(current))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
        }
    }

    auto buildBatch(const fs::path& root, boost::asio::random_access_file* file,
                    const std::function<void()>& check) -> BatchDownloadManifest
    {
        check();
        checkBatchPath(root);
        if (!fs::is_directory(root))
            throw std::system_error(std::make_error_code(std::errc::not_a_directory));
        BatchDownloadManifest result;
        result.root_ = fs::canonical(root);
        result.budget_ = 4096 + 8 * pathText(result.root_).size();
        for (fs::recursive_directory_iterator it(result.root_), end; it != end; ++it)
        {
            check();
            const auto& path = it->path();
            rejectLink(path);
            if (utils::filesystem::reservedUploadPath(path))
            {
                it.disable_recursion_pending();
                continue;
            }
            if (!utils::filesystem::validUploadFileName(path.filename()))
                throw std::invalid_argument("Invalid name");
            auto name = pathText(path.lexically_relative(result.root_));
            std::ranges::replace(name, '\\', '/');
            // Allow for vector growth, version, grant index, JSON escaping and restore data.
            result.budget_ += 1024 + 8 * name.size();
            if (file && (result.files_.size() + result.directories_.size() >= 10000 ||
                         result.budget_ > batch_bytes))
                throw std::length_error("Batch download limit");
            if (it->is_directory())
                result.directories_.push_back(std::move(name));
            else if (it->is_regular_file())
            {
                FileSnapshot info{};
                if (file)
                {
                    file->open(pathText(path).c_str(), boost::asio::file_base::read_only);
                    info = snapshot(*file);
                    file->close();
                    if (info.size_ >
                        std::numeric_limits<std::uint64_t>::max() - result.total_bytes_)
                        throw std::length_error("Batch size overflow");
                    result.total_bytes_ += info.size_;
                }
                result.files_.push_back({std::move(name), {}, std::move(info)});
            }
            else
                throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
        }
        std::ranges::sort(result.directories_);
        std::ranges::sort(result.files_, {}, &BatchDownloadFile::relative_path_);
        std::size_t index{};
        for (auto& item : result.files_)
            item.alias_ = alias(localPath(item.relative_path_), ++index);
        return result;
    }
} // namespace netdisk::service::transfer
