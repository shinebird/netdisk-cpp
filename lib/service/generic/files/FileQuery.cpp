#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"
#include "netdisk-cpp/utils/filesystem/ListRoots.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace netdisk::service::files
{
    namespace fs = std::filesystem;

    auto absolutePath(std::string_view text) -> fs::path
    {
        if (text.empty() || text.contains('\0'))
            throw std::invalid_argument("Invalid file path");
        std::u8string name(text.begin(), text.end());
#ifdef _WIN32
        if (name.size() == 2 && name.back() == u8':')
            name += u8'/';
#endif
        fs::path path(name);
        if (!path.is_absolute())
            throw std::invalid_argument("Expected an absolute file path");
        if (utils::filesystem::reservedUploadPath(path))
            throw std::system_error(std::make_error_code(std::errc::permission_denied));
        return path;
    }

    auto checkedStatus(const fs::path& path) -> fs::file_status
    {
        const auto status = fs::status(path);
        if (!fs::exists(status))
            throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory));
        return status;
    }

    namespace
    {
        auto utf8(const fs::path& path) -> std::string
        {
            const auto text = path.generic_u8string();
            return {text.begin(), text.end()};
        }

        auto describe(const data::ShareableFile& file) -> FileInfo
        {
            return {utf8(file.file_name_), utf8(file.absolute_path_), file.file_size_,
                    file.last_modified_, file.is_directory_};
        }
    } // namespace

    auto getFileInfo(std::string_view path) -> FileDetails
    {
        const auto file = absolutePath(path);
        const auto status = checkedStatus(file);
        return {describe(data::ShareableFile(file)),
                fs::is_regular_file(status) &&
                    utils::filesystem::isRegularFile(file).value_or(false)};
    }

    FileListing::FileListing(std::string_view path)
    {
        if (path == "root")
        {
            paths_ = utils::filesystem::listRoots();
            return;
        }
        auto file = absolutePath(path);
        const auto status = checkedStatus(file);
        if (fs::is_directory(status))
            directory_ = fs::directory_iterator(file);
        else if (fs::is_regular_file(status))
            paths_.push_back(std::move(file));
        else
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }

    auto FileListing::done() const noexcept -> bool
    {
        return index_ == paths_.size() && directory_ == fs::directory_iterator{};
    }

    auto FileListing::next(std::stop_token stop) -> std::optional<FileInfo>
    {
        while (!done() && !stop.stop_requested())
        {
            if (index_ != paths_.size())
                return describe(data::ShareableFile(paths_[index_++]));
            if (utils::filesystem::reservedUploadPath(directory_->path()))
            {
                ++directory_;
                continue;
            }
            auto file = describe(data::ShareableFile(*directory_));
            ++directory_;
            return file;
        }
        return std::nullopt;
    }
} // namespace netdisk::service::files
