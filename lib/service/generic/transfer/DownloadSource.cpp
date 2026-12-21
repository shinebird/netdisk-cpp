#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <cerrno>
#include <format>
#include <system_error>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/stat.h>
#endif

namespace netdisk::service::transfer
{
    auto snapshot(boost::asio::random_access_file& file) -> FileSnapshot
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
        const auto metadata = std::format("posix:{}:{}:{}:{}:{}", info.st_dev, info.st_ino, size,
                                          modified.tv_sec, modified.tv_nsec);
#endif
        utils::Sha256 hash;
        hash.add(metadata);
        return {.size_ = size, .version_ = hex(hash.digest())};
    }
} // namespace netdisk::service::transfer
