#include "netdisk-cpp/service/grpc/FileService.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"
#include "netdisk-cpp/utils/filesystem/ListRoots.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <google/protobuf/io/coded_stream.h>

namespace netdisk::service::grpc
{
    namespace fs = std::filesystem;
    namespace v1 = transfer::v1;

    namespace detail
    {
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

    } // namespace detail

    namespace
    {
        auto utf8(const fs::path& path) -> std::string
        {
            const auto text = path.generic_u8string();
            return {text.begin(), text.end()};
        }

        auto describe(const data::ShareableFile& file) -> v1::FileInfo
        {
            v1::FileInfo result;
            result.set_file_name(utf8(file.file_name_));
            result.set_absolute_path(utf8(file.absolute_path_));
            result.set_is_directory(file.is_directory_);
            if (file.file_size_)
                result.set_file_size(*file.file_size_);
            result.set_last_modified_ms(file.last_modified_);
            return result;
        }

        auto encodedSize(const v1::FileInfo& file) -> std::size_t
        {
            // Each embedded message has a one-byte field tag and a varint length.
            static_assert(v1::ListFilesResponse::kFilesFieldNumber == 1);
            const auto bytes = file.ByteSizeLong();
            return 1 + google::protobuf::io::CodedOutputStream::VarintSize64(bytes) + bytes;
        }
    } // namespace

    auto getFileInfo(std::string_view path) -> transfer::v1::GetFileInfoResponse
    {
        const auto file = detail::absolutePath(path);
        const auto status = detail::checkedStatus(file);
        transfer::v1::GetFileInfoResponse response;
        *response.mutable_file() = describe(data::ShareableFile(file));
        response.set_is_regular_file(fs::is_regular_file(status) &&
                                     utils::filesystem::isRegularFile(file).value_or(false));
        return response;
    }

    FileListing::FileListing(std::string_view path)
    {
        if (path == "root")
        {
            paths_ = utils::filesystem::listRoots();
            return;
        }
        auto file = detail::absolutePath(path);
        const auto status = detail::checkedStatus(file);
        if (fs::is_directory(status))
            directory_ = fs::directory_iterator(file);
        else if (fs::is_regular_file(status))
            paths_.push_back(std::move(file));
        else
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }

    auto FileListing::done() const noexcept -> bool
    {
        return !pending_ && index_ == paths_.size() && directory_ == fs::directory_iterator{};
    }

    auto FileListing::next(std::stop_token stop) -> transfer::v1::ListFilesResponse
    {
        constexpr int max_files = 128;
        constexpr std::size_t max_bytes = 256U * 1024U;
        transfer::v1::ListFilesResponse batch;
        std::size_t bytes{};
        while (!done() && batch.files_size() < max_files && !stop.stop_requested())
        {
            if (!pending_)
            {
                if (index_ != paths_.size())
                    pending_ = describe(data::ShareableFile(paths_[index_++]));
                else
                {
                    if (utils::filesystem::reservedUploadPath(directory_->path()))
                    {
                        ++directory_;
                        continue;
                    }
                    pending_ = describe(data::ShareableFile(*directory_));
                    ++directory_;
                }
            }
            const auto size = encodedSize(*pending_);
            if (size > max_bytes)
                throw std::length_error("File entry exceeds the response limit");
            if (size > max_bytes - bytes)
                break;
            *batch.add_files() = std::move(*pending_);
            pending_.reset();
            bytes += size;
        }
        return batch;
    }
} // namespace netdisk::service::grpc
