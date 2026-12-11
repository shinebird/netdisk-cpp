#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>

#include <boost/json.hpp>

namespace netdisk::data
{
    ShareableFile::ShareableFile(const std::filesystem::path& path)
        : file_size_(utils::filesystem::getFileSize(path)), file_name_(path.filename()),
          absolute_path_(std::filesystem::absolute(path)),
          is_directory_(utils::filesystem::isDirectory(path).value_or(false)),
          last_modified_(utils::filesystem::lastWriteTime(path).value_or(0LL))
    {
    }

    ShareableFile::ShareableFile(const std::filesystem::directory_entry& entry)
#ifdef _WIN32
        : file_name_(entry.path().filename()),
          absolute_path_(std::filesystem::absolute(entry.path())), is_directory_(false),
          last_modified_(0)
    {
        std::error_code ec;
        const auto status = entry.symlink_status(ec);
        if (ec || std::filesystem::is_symlink(status))
        {
            // Preserve the path-based handling of link targets.
            *this = ShareableFile(entry.path());
            return;
        }
        is_directory_ = std::filesystem::is_directory(status);
        if (std::filesystem::is_regular_file(status))
        {
            const auto size = entry.file_size(ec);
            if (!ec)
                file_size_ = size;
        }
        const auto modified = entry.last_write_time(ec);
        if (!ec)
        {
            const auto utc = std::filesystem::file_time_type::clock::to_sys(modified);
            last_modified_ = std::max<std::time_t>(
                0, std::chrono::duration_cast<std::chrono::milliseconds>(utc.time_since_epoch())
                       .count());
        }
    }
#else
        : ShareableFile(entry.path())
    {
    }
#endif

    void tag_invoke(const boost::json::value_from_tag&, boost::json::value& json_value,
                    const ShareableFile& shareable_file)
    {
        boost::json::object result = {
            {         "fileSize",shareable_file.file_size_.value_or(0)                                 },
            {"fileSizeAvailable",                           shareable_file.file_size_.has_value()},
            {         "fileName",
             std::bit_cast<char* const>(shareable_file.file_name_.generic_u8string().c_str())    },
            {     "absolutePath",
             std::bit_cast<char* const>(shareable_file.absolute_path_.generic_u8string().c_str())},
            {      "isDirectory",                                    shareable_file.is_directory_},
            {     "lastModified",                                   shareable_file.last_modified_},
        };
        json_value = result;
    }
} // namespace netdisk::data
