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

    namespace disk = utils::filesystem;
    auto absolutePath(std::string_view text, bool inspect) -> fs::path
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
        if (inspect)
        {
            while (path.has_relative_path() && path.filename().empty())
                path = path.parent_path();
            return path;
        }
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

    void validateLinks(const FileInfo& file, bool inspect, std::optional<bool> regular)
    {
        if (file.link_info_.has_value() != inspect)
            throw std::runtime_error("Unexpected link metadata");
        if (!inspect)
            return;
        const auto& links = *file.link_info_;
        using Kind = disk::EntryKind;
        const bool plain = links.kind_ == Kind::regular;
        if (file.is_directory_ != (links.kind_ == Kind::directory) ||
            (regular && *regular != plain) ||
            (links.hard_link_count_ && (!plain || !*links.hard_link_count_)) ||
            (links.target_ && (!regular || links.kind_ != Kind::symbolic_link ||
                               links.target_->empty() || links.target_->size() > 4096 ||
                               links.target_->contains('\\') || links.target_->contains(':') ||
                               links.target_->starts_with('/') || links.target_->contains('\0'))))
            throw std::runtime_error("Inconsistent link metadata");
    }

    auto inspectedFile(const fs::path& path, disk::InspectedEntry entry) -> FileInfo
    {
        return {utf8(path.has_filename() ? path.filename() : path),
                utf8(path),
                entry.size_,
                entry.modified_ms_,
                entry.links_.kind_ == disk::EntryKind::directory,
                std::move(entry.links_)};
    }

    auto getFileInfo(std::string_view path, const QueryOptions& options) -> FileDetails
    {
        if (options.same_file_as_ && !options.inspect_links_)
            throw std::invalid_argument("File comparison requires link inspection");
        const auto file = absolutePath(path, options.inspect_links_);
        if (options.inspect_links_)
        {
            std::optional<fs::path> other;
            if (options.same_file_as_)
                other = absolutePath(*options.same_file_as_, true);
            auto entry = disk::inspectEntry(file, true, other);
            const bool regular = entry.links_.kind_ == disk::EntryKind::regular;
            const auto same = entry.same_file_;
            return {inspectedFile(file, std::move(entry)), regular, same};
        }
        const auto status = checkedStatus(file);
        return {describe(data::ShareableFile(file)),
                fs::is_regular_file(status) &&
                    utils::filesystem::isRegularFile(file).value_or(false)};
    }

    FileListing::FileListing(std::string_view path, bool inspect) : inspect_(inspect)
    {
        if (path == "root")
        {
            paths_ = utils::filesystem::listRoots();
            return;
        }
        auto file = absolutePath(path, inspect);
        if (inspect)
        {
            auto entry = disk::inspectEntry(file);
            if (entry.links_.kind_ == disk::EntryKind::directory)
                links_ = std::make_unique<disk::LinkDirectory>(file);
            else
                single_ = inspectedFile(file, std::move(entry));
            return;
        }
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
        return !single_ && !links_ && index_ == paths_.size() &&
               directory_ == fs::directory_iterator{};
    }

    auto FileListing::next(std::stop_token stop) -> std::optional<FileInfo>
    {
        while (!done() && !stop.stop_requested())
        {
            if (inspect_)
            {
                if (single_)
                    return std::exchange(single_, {});
                const auto path = links_ ? links_->next() : paths_[index_++];
                if (path.empty())
                {
                    links_.reset();
                    break;
                }
                try
                {
                    return inspectedFile(path,
                                         links_ ? links_->inspect(path) : disk::inspectEntry(path));
                }
                catch (const std::system_error& e)
                {
                    auto code = e.code();
                    if (code != std::errc::permission_denied &&
                        code != std::errc::operation_not_permitted &&
                        code != std::errc::no_such_file_or_directory &&
                        code != std::errc::operation_not_supported &&
                        code != std::errc::not_a_directory &&
                        code != std::errc::illegal_byte_sequence)
                        throw;
                    continue;
                }
            }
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
