#pragma once

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <system_error>
#include <vector>

#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <share.h>
    #include <windows.h>
#else
    #include <boost/scope/unique_fd.hpp>

    #include <fcntl.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace netdisk::utils::compression::detail
{
    // Pin each Windows directory against replacement while using its pathname. On POSIX,
    // child operations are relative to an open directory descriptor.
    class ExtractionDirectory
    {
            using Path = std::filesystem::path;
            Path path_;
#ifdef _WIN32
            struct CloseDirectory
            {
                    void operator()(void* handle) const noexcept { CloseHandle(handle); }
            };
            std::vector<std::unique_ptr<void, CloseDirectory>> handles_;

            [[noreturn]] static void windowsError(const Path& path, DWORD code)
            {
                throw std::filesystem::filesystem_error(
                    "Access extraction path", path,
                    {static_cast<int>(code), std::system_category()});
            }
#else
            boost::scope::unique_fd descriptor_;
#endif
            [[noreturn]] static void conflict(const Path& path)
            {
                throw std::filesystem::filesystem_error(
                    "Conflicting extraction path", path,
                    std::make_error_code(std::errc::file_exists));
            }

        public:
            explicit ExtractionDirectory(const Path& directory, bool create = true)
            {
                const auto absolute = std::filesystem::absolute(directory).lexically_normal();
                path_ = absolute.root_path();
#ifndef _WIN32
                descriptor_.reset(::open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
                if (!descriptor_.allocated())
                {
                    throw std::system_error(errno, std::generic_category(), "Open extraction root");
                }
#endif
                openDirectories(absolute.relative_path(), create);
            }

            // The caller keeps root open throughout extraction. Only pin the entry's
            // subdirectories.
            ExtractionDirectory(const ExtractionDirectory& root, const Path& relative,
                                bool create = true)
                : path_(root.path_)
            {
#ifndef _WIN32
                descriptor_.reset(::fcntl(root.descriptor_.get(), F_DUPFD_CLOEXEC, 0));
                if (!descriptor_.allocated())
                {
                    throw std::system_error(errno, std::generic_category(),
                                            "Duplicate extraction root");
                }
#endif
                openDirectories(relative, create);
            }

        private:
            void openDirectories(const Path& relative, bool create = true)
            {
                for (const auto& part : relative)
                {
                    if (part.empty() || part == ".")
                    {
                        continue;
                    }
                    path_ /= part;
#ifdef _WIN32
                    auto open = [&]() -> HANDLE
                    {
                        return CreateFileW(
                            path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                    };
                    auto* handle = open();
                    if (create && handle == INVALID_HANDLE_VALUE &&
                        GetLastError() == ERROR_FILE_NOT_FOUND)
                    {
                        if (CreateDirectoryW(path_.c_str(), nullptr) == FALSE &&
                            GetLastError() != ERROR_ALREADY_EXISTS)
                        {
                            windowsError(path_, GetLastError());
                        }
                        handle = open();
                    }
                    if (handle == INVALID_HANDLE_VALUE)
                    {
                        windowsError(path_, GetLastError());
                    }
                    std::unique_ptr<void, CloseDirectory> guard(handle);
                    BY_HANDLE_FILE_INFORMATION info{};
                    if (GetFileInformationByHandle(handle, &info) == FALSE)
                    {
                        windowsError(path_, GetLastError());
                    }
                    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                    {
                        conflict(path_);
                    }
                    handles_.push_back(std::move(guard));
#else
                    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
                    int next = ::openat(descriptor_.get(), part.c_str(), flags);
                    if (create && next < 0 && errno == ENOENT)
                    {
                        if (::mkdirat(descriptor_.get(), part.c_str(), 0777) != 0 &&
                            errno != EEXIST)
                        {
                            throw std::system_error(errno, std::generic_category(),
                                                    "Create extraction directory");
                        }
                        next = ::openat(descriptor_.get(), part.c_str(), flags);
                    }
                    if (next < 0)
                    {
                        throw std::system_error(errno, std::generic_category(),
                                                "Open extraction directory");
                    }
                    descriptor_.reset(next);
#endif
                }
            }

        public:
            auto path() const -> const Path& { return path_; }
#ifndef _WIN32
            auto descriptor() const -> int { return descriptor_.get(); }
#endif
            [[nodiscard]] auto replaceFile(const Path& name, bool replace = true) const
                -> std::unique_ptr<std::FILE, decltype(&std::fclose)>
            {
#ifdef _WIN32
                const auto path = path_ / name;
                const auto attributes = GetFileAttributesW(path.c_str());
                if (attributes != INVALID_FILE_ATTRIBUTES)
                {
                    if (!replace ||
                        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                       FILE_ATTRIBUTE_DEVICE)) != 0)
                    {
                        conflict(path);
                    }
                    if (DeleteFileW(path.c_str()) == FALSE &&
                        GetLastError() != ERROR_FILE_NOT_FOUND)
                    {
                        windowsError(path, GetLastError());
                    }
                }
                else if (GetLastError() != ERROR_FILE_NOT_FOUND)
                {
                    windowsError(path, GetLastError());
                }
                auto* file = _wfsopen(path.c_str(), L"wbx", _SH_DENYWR);
#else
                struct stat status{};
                if (::fstatat(descriptor_.get(), name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0)
                {
                    if (!replace || !S_ISREG(status.st_mode))
                    {
                        conflict(path_ / name);
                    }
                    if (::unlinkat(descriptor_.get(), name.c_str(), 0) != 0 && errno != ENOENT)
                    {
                        throw std::system_error(errno, std::generic_category(),
                                                "Replace extracted file");
                    }
                }
                else if (errno != ENOENT)
                {
                    throw std::system_error(errno, std::generic_category(),
                                            "Inspect extraction path");
                }
                boost::scope::unique_fd fd(
                    ::openat(descriptor_.get(), name.c_str(),
                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
                if (!fd.allocated())
                {
                    throw std::system_error(errno, std::generic_category(),
                                            "Create extracted file");
                }
                auto* file = ::fdopen(fd.get(), "wb");
                if (file != nullptr)
                {
                    fd.release();
                }
#endif
                if (file == nullptr)
                {
                    throw std::system_error(errno, std::generic_category(), "Open extracted file");
                }
                return {file, &std::fclose};
            }
    };
} // namespace netdisk::utils::compression::detail
