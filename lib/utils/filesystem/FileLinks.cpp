#include "netdisk-cpp/utils/filesystem/FileLinks.hpp"
#include "../compression/ExtractionDirectory.hpp"
#include "FileIdentity.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <boost/locale/utf.hpp>

#ifdef _WIN32
    #include <winioctl.h>
#else
    #include <dirent.h>
#endif

namespace netdisk::utils::filesystem
{
    namespace fs = std::filesystem;
    namespace
    {
        using Kind = EntryKind;
        using Directory = compression::detail::ExtractionDirectory;
        constexpr std::array<std::string_view, 5> names{"REGULAR", "DIRECTORY", "SYMBOLIC_LINK",
                                                        "REPARSE_POINT", "OTHER"};
        [[noreturn]] void deny(std::errc code = std::errc::permission_denied)
        {
            throw std::system_error(std::make_error_code(code));
        }

        void checkName(const fs::path& name)
        {
            if (!validUploadFileName(name) || protectedEntryName(name))
                deny();
        }

        void checkPath(const fs::path& path)
        {
            if (!path.is_absolute())
                throw std::invalid_argument("Expected an absolute path");
#ifdef _WIN32
            auto drive = path.root_name().native();
            if (drive.size() != 2 || drive[1] != L':' ||
                GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE)
                deny();
#endif
            for (const auto& part : path.relative_path())
                if (!part.empty())
                    checkName(part);
        }

        auto pin(const fs::path& path) -> Directory
        {
            checkPath(path);
            try
            {
                return Directory(path, false);
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::file_exists ||
                    e.code() == std::errc::too_many_symbolic_link_levels)
                    deny(std::errc::operation_not_supported);
                throw;
            }
        }

        auto visibleTarget(const fs::path& path) -> std::optional<std::string>
        {
            if (path.empty() || path.has_root_path())
                return {};
            for (const auto& part : path)
                if (part != "." && part != ".." &&
                    (!validUploadFileName(part) || protectedEntryName(part)))
                    return {};
            const auto raw = path.generic_u8string();
            if (raw.size() > 4096)
                return {};
            std::string value(raw.begin(), raw.end());
            if (value.contains(':') || value.contains('\\'))
                return {};
            using namespace boost::locale::utf;
            auto it = value.begin();
            while (it != value.end())
            {
                auto cp = utf_traits<char>::decode(it, value.end());
                if (!is_valid_codepoint(cp) || cp < 32 || cp == 127)
                    return {};
            }
            return value;
        }

#ifdef _WIN32
        struct Close
        {
                void operator()(void* handle) const noexcept { CloseHandle(handle); }
        };
        using Handle = std::unique_ptr<void, Close>;
        [[noreturn]] void fail(DWORD error)
        {
            throw std::system_error(static_cast<int>(error), std::system_category());
        }
        auto openEntry(const fs::path& path) -> Handle
        {
            auto h = CreateFileW(
                path.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                fail(GetLastError());
            return Handle(h);
        }

        // Use the substitute name and the relative flag from the same open link.
        auto readTarget(HANDLE h) -> std::optional<std::string>
        {
            struct Header
            {
                    DWORD tag_;
                    WORD length_, reserved_, offset_, size_, print_offset_, print_size_;
                    DWORD flags_;
            };
            static_assert(sizeof(Header) == 20);
            std::array<std::byte, MAXIMUM_REPARSE_DATA_BUFFER_SIZE> data;
            DWORD count{};
            if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, data.data(),
                                 static_cast<DWORD>(data.size()), &count, nullptr) ||
                count < sizeof(Header))
                return {};
            Header header{};
            std::memcpy(&header, data.data(), sizeof(header));
            if (header.tag_ != IO_REPARSE_TAG_SYMLINK || header.flags_ != 1 || header.size_ % 2 ||
                header.offset_ % 2 || header.size_ > 8192 ||
                sizeof(header) + header.offset_ + header.size_ > count)
                return {};
            std::wstring target(header.size_ / sizeof(wchar_t), L'\0');
            std::memcpy(target.data(), data.data() + sizeof(header) + header.offset_, header.size_);
            if (target.contains(L'\0'))
                return {};
            if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target.data(),
                                     static_cast<int>(target.size()), nullptr, 0, nullptr, nullptr))
                return {};
            return visibleTarget(target);
        }

        auto databaseIdentity(const fs::path& path) -> std::string
        {
            auto h = openEntry(path);
            auto id = fileIdentity(h.get());
            if (!id)
                deny();
            return *id;
        }
#else
        auto databaseIdentity(const fs::path& path) -> std::string
        {
            struct stat s{};
            if (::lstat(path.c_str(), &s))
                throw std::system_error(errno, std::generic_category());
            return fileIdentity(s);
        }
#endif
        void checkAliases(const std::string& id)
        {
            for (const auto* suffix : {"", "-journal", "-wal", "-shm"})
            {
                auto db = uploadDatabasePath();
                db += suffix;
                try
                {
                    if (databaseIdentity(db) == id)
                        deny();
                }
                catch (const std::system_error& e)
                {
                    if (e.code() != std::errc::no_such_file_or_directory)
                        deny();
                }
            }
        }

        struct Entry
        {
                InspectedEntry value_;
                std::optional<std::string> identity_;
#ifdef _WIN32
                Handle handle_;
#else
                boost::scope::unique_fd handle_;
#endif
                Entry(const Directory& parent, const fs::path& path, bool detail, bool compare)
                {
                    const auto name = path.filename();
                    if (!name.empty())
                        checkName(name);
                    auto& links = value_.links_;
#ifdef _WIN32
                    (void)parent;
                    handle_ = openEntry(path);
                    auto h = handle_.get();
                    BY_HANDLE_FILE_INFORMATION s{};
                    if (!GetFileInformationByHandle(h, &s))
                        fail(GetLastError());
                    if (name.native().contains(L'~'))
                    {
                        // A DOS alias must not bypass the temporary-name filter.
                        WIN32_FIND_DATAW data{};
                        const auto find = FindFirstFileW(path.c_str(), &data);
                        if (find == INVALID_HANDLE_VALUE)
                            deny();
                        FindClose(find);
                        checkName(data.cFileName);
                    }
                    auto ticks =
                        (static_cast<std::int64_t>(s.ftLastWriteTime.dwHighDateTime) << 32) |
                        s.ftLastWriteTime.dwLowDateTime;
                    value_.modified_ms_ = ticks / 10000 - 11644473600000LL;
                    if (s.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                    {
                        FILE_ATTRIBUTE_TAG_INFO tag{};
                        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag,
                                                         sizeof(tag)) &&
                            tag.ReparseTag == IO_REPARSE_TAG_SYMLINK)
                        {
                            links.kind_ = Kind::symbolic_link;
                            if (detail)
                                links.target_ = readTarget(h);
                        }
                        else
                            links.kind_ = Kind::reparse_point;
                    }
                    else if (s.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        links.kind_ = Kind::directory;
                    else if (!(s.dwFileAttributes & FILE_ATTRIBUTE_DEVICE))
                    {
                        links.kind_ = Kind::regular;
                        value_.size_ =
                            (static_cast<std::uint64_t>(s.nFileSizeHigh) << 32) | s.nFileSizeLow;
                        if (s.nNumberOfLinks)
                            links.hard_link_count_ = s.nNumberOfLinks;
                        if (compare || s.nNumberOfLinks != 1)
                            identity_ = fileIdentity(h);
                    }
#else
                    auto leaf = name.empty() ? "." : name.c_str();
                    const auto fd = parent.descriptor();
                    struct stat s{};
                    if (::fstatat(fd, leaf, &s, AT_SYMLINK_NOFOLLOW))
                        throw std::system_error(errno, std::generic_category());
                    if (compare && S_ISREG(s.st_mode))
                    {
                        handle_.reset(
                            ::openat(fd, leaf, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
                        if (!handle_.allocated() || ::fstat(handle_.get(), &s))
                            throw std::system_error(errno, std::generic_category());
                    }
                    value_.modified_ms_ = s.st_mtim.tv_sec * 1000LL + s.st_mtim.tv_nsec / 1000000;
                    if (S_ISLNK(s.st_mode))
                    {
                        links.kind_ = Kind::symbolic_link;
                        if (detail)
                        {
                            std::array<char, 4097> buffer;
                            auto n = ::readlinkat(fd, leaf, buffer.data(), buffer.size());
                            if (n > 0 && static_cast<std::size_t>(n) < buffer.size())
                                links.target_ = visibleTarget(std::string(buffer.data(), n));
                        }
                    }
                    else if (S_ISDIR(s.st_mode))
                        links.kind_ = Kind::directory;
                    else if (S_ISREG(s.st_mode))
                    {
                        links.kind_ = Kind::regular;
                        links.hard_link_count_ = s.st_nlink;
                        value_.size_ = s.st_size;
                        if (compare || s.st_nlink != 1)
                            identity_ = fileIdentity(s);
                    }
#endif
                    if (compare && !identity_)
                        deny(std::errc::operation_not_supported);
                    if (links.kind_ == Kind::regular && links.hard_link_count_ != 1)
                    {
                        if (!identity_)
                            deny();
                        checkAliases(*identity_);
                    }
                }
        };
    } // namespace

    auto entryKindName(EntryKind kind) -> std::string_view
    {
        return names.at(std::to_underlying(kind));
    }
    auto parseEntryKind(std::string_view name) -> EntryKind
    {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == name)
                return static_cast<Kind>(i);
        throw std::invalid_argument("Unknown file kind");
    }

    auto inspectEntry(const fs::path& path, bool detail, const std::optional<fs::path>& compare)
        -> InspectedEntry
    {
        auto parent = pin(path.parent_path());
        Entry entry(parent, path, detail, compare.has_value());
        if (compare)
        {
            auto other_parent = pin(compare->parent_path());
            Entry other(other_parent, *compare, false, true);
            entry.value_.same_file_ = entry.identity_ == other.identity_;
        }
        return std::move(entry.value_);
    }

    struct LinkDirectory::Impl
    {
            Directory parent_;
#ifdef _WIN32
            fs::directory_iterator cursor_;
            explicit Impl(const fs::path& p) : parent_(pin(p)), cursor_(p) {}
#else
            struct CloseDir
            {
                    void operator()(DIR* dir) const noexcept { ::closedir(dir); }
            };
            std::unique_ptr<DIR, CloseDir> cursor_;
            explicit Impl(const fs::path& p) : parent_(pin(p))
            {
                boost::scope::unique_fd fd(::fcntl(parent_.descriptor(), F_DUPFD_CLOEXEC, 0));
                if (!fd.allocated())
                    throw std::system_error(errno, std::generic_category());
                cursor_.reset(::fdopendir(fd.get()));
                if (!cursor_)
                    throw std::system_error(errno, std::generic_category());
                fd.release();
            }
#endif
    };
    LinkDirectory::LinkDirectory(const fs::path& path) : impl_(std::make_unique<Impl>(path)) {}
    LinkDirectory::~LinkDirectory() = default;
    auto LinkDirectory::next() -> fs::path
    {
        auto& it = impl_->cursor_;
#ifdef _WIN32
        if (it != fs::directory_iterator{})
        {
            auto path = it->path();
            ++it;
            return path;
        }
#else
        for (;;)
        {
            errno = 0;
            auto* e = ::readdir(it.get());
            if (!e)
            {
                if (errno)
                    throw std::system_error(errno, std::generic_category());
                break;
            }
            std::string_view name = e->d_name;
            if (name != "." && name != "..")
                return impl_->parent_.path() / name;
        }
#endif
        return {};
    }
    auto LinkDirectory::inspect(const fs::path& path) const -> InspectedEntry
    {
        if (path.parent_path() != impl_->parent_.path())
            deny();
        return Entry(impl_->parent_, path, false, false).value_;
    }
} // namespace netdisk::utils::filesystem
