#include "netdisk-cpp/service/grpc/Download.hpp"
#include "netdisk-cpp/service/grpc/FileService.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <filesystem>
#include <format>
#include <iterator>
#include <stdexcept>
#include <system_error>

#include <boost/algorithm/hex.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/cobalt/op.hpp>

#include <openssl/sha.h>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/stat.h>
#endif

namespace netdisk::service::grpc
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace v1 = transfer::v1;
        using enum ::grpc::StatusCode;

        struct Snapshot
        {
                std::uint64_t size_;
                std::string version_;
        };

        // Hash only the metadata. The token is opaque and does not require a pass over the file.
        auto versionTag(const std::string& metadata) -> std::string
        {
            std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
            if (!SHA256(reinterpret_cast<const unsigned char*>(metadata.data()), metadata.size(),
                        digest.data()))
                throw std::runtime_error("Could not build file version");
            std::string tag;
            tag.reserve(digest.size() * 2);
            boost::algorithm::hex_lower(digest, std::back_inserter(tag));
            return tag;
        }

        auto snapshot(asio::random_access_file& file) -> Snapshot
        {
            const auto handle = file.native_handle();
#ifdef _WIN32
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle, &info))
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
            if (GetFileType(handle) != FILE_TYPE_DISK ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)))
                throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
            const auto size =
                (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            const auto metadata =
                std::format("win:{}:{}:{}:{}:{}:{}", info.dwVolumeSerialNumber, info.nFileIndexHigh,
                            info.nFileIndexLow, size, info.ftLastWriteTime.dwHighDateTime,
                            info.ftLastWriteTime.dwLowDateTime);
#else
            struct stat info{};
            if (::fstat(handle, &info) != 0)
                throw std::system_error(errno, std::generic_category());
            if (!S_ISREG(info.st_mode))
                throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
            const auto size = static_cast<std::uint64_t>(info.st_size);
    #ifdef __APPLE__
            const auto modified = info.st_mtimespec;
    #else
            const auto modified = info.st_mtim;
    #endif
            const auto metadata = std::format("posix:{}:{}:{}:{}:{}", info.st_dev, info.st_ino,
                                              size, modified.tv_sec, modified.tv_nsec);
#endif
            return {.size_ = size, .version_ = versionTag(metadata)};
        }
    } // namespace

    Download::Download(const boost::asio::any_io_executor& executor) : file_(executor) {}

    auto Download::open(const v1::DownloadFileRequest& request, v1::DownloadHeader& header)
        -> ::grpc::Status
    {
        const auto path = detail::absolutePath(request.path());
        const auto& range = request.range();
        if (request.has_range() && range.has_last() && range.last() < range.first())
            return {INVALID_ARGUMENT, "Reversed byte range"};
        if (request.has_suffix_length() && !request.suffix_length())
            return {INVALID_ARGUMENT, "Empty suffix"};
        if (!std::filesystem::is_regular_file(detail::checkedStatus(path)))
            return {FAILED_PRECONDITION, "Expected a regular file"};

        const auto name = path.u8string();
        boost::system::error_code error;
        file_.open(reinterpret_cast<const char*>(name.c_str()), asio::file_base::read_only, error);
        if (error)
            throw std::system_error(static_cast<std::error_code>(error));

        const auto initial = snapshot(file_);
        if (request.has_if_version() && request.if_version() != initial.version_)
            return {FAILED_PRECONDITION, "File version mismatch"};
        version_ = initial.version_;
        remaining_ = initial.size_;
        if (request.has_range())
        {
            if (range.first() >= initial.size_)
                return {OUT_OF_RANGE, "Range starts outside file"};
            offset_ = range.first();
            const auto last =
                range.has_last() ? std::min(range.last(), initial.size_ - 1) : initial.size_ - 1;
            remaining_ = last - offset_ + 1;
        }
        else if (request.has_suffix_length())
        {
            if (!initial.size_)
                return {OUT_OF_RANGE, "Empty file has no suffix"};
            remaining_ = std::min(request.suffix_length(), initial.size_);
            offset_ = initial.size_ - remaining_;
        }

        header.set_file_size(initial.size_);
        header.set_offset(offset_);
        header.set_length(remaining_);
        header.set_version(version_);
        return ::grpc::Status::OK;
    }

    auto Download::read(v1::DownloadChunk& chunk) -> cobalt::task<::grpc::Status>
    {
        constexpr std::uint64_t block_size = 256U * 1024U;
        auto& data = *chunk.mutable_data();
        data.resize(static_cast<std::size_t>(std::min(remaining_, block_size)));
        auto [error, count] = co_await file_.async_read_some_at(offset_, asio::buffer(data),
                                                                asio::as_tuple(cobalt::use_op));
        if (error == asio::error::operation_aborted)
            co_return ::grpc::Status(CANCELLED, "Read cancelled");
        if (error && error != asio::error::eof)
            throw std::system_error(static_cast<std::error_code>(error));
        if (!count)
            co_return ::grpc::Status(DATA_LOSS, "Unexpected end of file");

        data.resize(count);
        chunk.set_offset(offset_);
        offset_ += count;
        remaining_ -= count;
        co_return ::grpc::Status::OK;
    }

    void Download::cancel() noexcept
    {
        boost::system::error_code ignored;
        file_.cancel(ignored);
    }

    auto Download::verify() -> ::grpc::Status
    {
        if (snapshot(file_).version_ != version_)
            return {ABORTED, "File changed during download"};
        return ::grpc::Status::OK;
    }
} // namespace netdisk::service::grpc
