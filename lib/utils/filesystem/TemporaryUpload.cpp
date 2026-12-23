#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <bit>
#include <format>
#include <string_view>
#include <system_error>

#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/stat.h>
#endif

namespace netdisk::utils::filesystem
{
    namespace asio = boost::asio;
    namespace fs = std::filesystem;

    auto uploadSnapshot(const fs::path& p, bool unique) -> std::optional<UploadSnapshot>
    {
#ifdef _WIN32
        auto handle = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
        boost::scope::scope_exit close([&] { CloseHandle(handle); });
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info))
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
        if ((info.dwFileAttributes &
             (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_DIRECTORY)) ||
            (unique && info.nNumberOfLinks != 1))
            return {};
        const auto size =
            (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        return UploadSnapshot{std::format("{}:{}:{}:{}:{}", info.dwVolumeSerialNumber,
                                          info.nFileIndexHigh, info.nFileIndexLow,
                                          info.ftCreationTime.dwHighDateTime,
                                          info.ftCreationTime.dwLowDateTime),
                              std::format("{}:{}:{}", size, info.ftLastWriteTime.dwHighDateTime,
                                          info.ftLastWriteTime.dwLowDateTime),
                              size};
#else
        struct stat info{};
        if (lstat(p.c_str(), &info) != 0)
            throw std::system_error(errno, std::generic_category());
        if (!S_ISREG(info.st_mode) || (unique && info.st_nlink != 1))
            return {};
        return UploadSnapshot{
            std::format("{}:{}", info.st_dev, info.st_ino),
            std::format("{}:{}:{}", info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec),
            static_cast<std::uint64_t>(info.st_size)};
#endif
    }

    auto uploadDatabasePath() -> const fs::path&
    {
        static const auto path =
            fs::canonical(boost::dll::program_location().native()).parent_path() / "uploads.db";
        return path;
    }

    namespace
    {
        auto normalizedName(const fs::path& path) -> fs::path::string_type
        {
            auto name = path.filename().native();
#ifdef _WIN32
            if (const auto colon = name.find(L':'); colon != name.npos)
                name.resize(colon);
            while (name.ends_with(L'.') || name.ends_with(L' '))
                name.pop_back();
            for (auto& ch : name)
                if (ch >= L'A' && ch <= L'Z')
                    ch += L'a' - L'A';
#endif
            return name;
        }
        auto temporaryName(const fs::path::string_type& name) -> bool
        {
            return name.starts_with(fs::path(".netdisk-upload-").native()) ||
                   name.starts_with(fs::path(".netdisk-download-").native());
        }
        auto databaseName(const fs::path::string_type& name) -> bool
        {
            return name == fs::path("uploads.db").native() ||
                   name.starts_with(fs::path("uploads.db-").native());
        }
        auto reservedName(const fs::path& path) -> bool
        {
            const auto name = normalizedName(path);
            if (temporaryName(name))
                return true;
            if (!databaseName(name))
                return false;
            std::error_code ec;
            const auto parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
            return fs::equivalent(parent, uploadDatabasePath().parent_path(), ec) || ec;
        }
    } // namespace

    // The inspection path must not resolve a link, even to check its name.
    auto protectedEntryName(const fs::path& path) -> bool
    {
        const auto name = normalizedName(path);
        return temporaryName(name) || databaseName(name);
    }

    auto reservedUploadPath(const fs::path& path) -> bool
    {
        if (path.empty())
            return false;
        if (reservedName(path))
            return true;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec))
            return false;
        const auto resolved = fs::canonical(path, ec);
        if (!ec && resolved != path && reservedName(resolved))
            return true;
        if (fs::hard_link_count(path, ec) > 1 && !ec)
        {
            for (const auto* suffix : {"", "-journal", "-wal", "-shm"})
            {
                auto db = uploadDatabasePath();
                db += suffix;
                if (fs::equivalent(path, db, ec))
                    return true;
            }
        }
        return false;
    }

    auto publicationMutex() -> std::mutex&
    {
        static std::mutex mutex;
        return mutex;
    }

    auto validUploadFileName(const fs::path& name) -> bool
    {
        if (name.empty() || name != name.filename() || name == "." || name == "..")
        {
            return false;
        }
#ifdef _WIN32
        const auto& text = name.native();
        if (text.find_first_of(L"<>:\"|?*") != std::wstring::npos || text.back() == L'.' ||
            text.back() == L' ' ||
            std::ranges::any_of(text, [](wchar_t letter) { return letter < L' '; }))
        {
            return false;
        }
        // The Windows device-name rules also apply before an extension.
        auto stem = text.substr(0, text.find(L'.'));
        while (stem.ends_with(L' '))
        {
            stem.pop_back();
        }
        for (auto& letter : stem)
        {
            if (letter >= L'a' && letter <= L'z')
            {
                letter -= L'a' - L'A';
            }
        }
        if (stem == L"CON" || stem == L"NUL" || stem == L"AUX" || stem == L"PRN" ||
            stem == L"CONIN$" || stem == L"CONOUT$")
        {
            return false;
        }
        if (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
            std::wstring_view(L"0123456789\u00b9\u00b2\u00b3").contains(stem.back()))
        {
            return false;
        }
#endif
        return true;
    }

    TemporaryUpload::TemporaryUpload(const fs::path& directory,
                                     const asio::any_io_executor& executor)
        : file_(executor)
    {
        fs::create_directories(directory);
        boost::system::error_code error;
        for (;;)
        {
            path_ = directory /
                    (boost::uuids::to_string(boost::uuids::random_generator()()) + ".upload");
            const auto utf8 = path_.u8string();
            static_cast<void>(file_.open(std::bit_cast<const char*>(utf8.c_str()),
                                         asio::file_base::write_only | asio::file_base::create |
                                             asio::file_base::exclusive,
                                         error));
            if (error != boost::system::errc::file_exists)
            {
                break;
            }
        }
        if (error)
        {
            throw boost::system::system_error(error);
        }
    }

    TemporaryUpload::~TemporaryUpload()
    {
        if (!path_.empty())
        {
            boost::system::error_code close_error;
            if (file_.is_open())
            {
                static_cast<void>(file_.close(close_error));
            }
            std::error_code remove_error;
            fs::remove(path_, remove_error);
        }
    }

    auto TemporaryUpload::publish(const fs::path& target, bool confirmed) -> bool
    {
        if (file_.is_open())
            file_.close();
        std::lock_guard lock(publicationMutex());
        return publishUpload(path_, target, confirmed);
    }

    auto publishUpload(fs::path& path_, const fs::path& target, bool confirmed) -> bool
    {
        if (reservedUploadPath(target))
            throw std::system_error(std::make_error_code(std::errc::permission_denied));
        std::error_code error;
#ifdef _WIN32
        if (MoveFileExW(path_.c_str(), target.c_str(), confirmed ? MOVEFILE_REPLACE_EXISTING : 0) ==
            FALSE)
        {
            error = {static_cast<int>(GetLastError()), std::system_category()};
        }
#else
        if (confirmed)
        {
            fs::rename(path_, target, error);
        }
        else
        {
            fs::create_hard_link(path_, target, error);
        }
#endif
        if (error)
        {
            if (!confirmed && error == std::errc::file_exists && fs::is_regular_file(target))
            {
                return false;
            }
            throw fs::filesystem_error("Publish upload", path_, target, error);
        }
#ifdef _WIN32
        path_.clear();
#else
        if (confirmed)
        {
            path_.clear();
        }
#endif
        return true;
    }
} // namespace netdisk::utils::filesystem
