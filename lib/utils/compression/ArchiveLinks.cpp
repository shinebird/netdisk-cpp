#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "../filesystem/FileIdentity.hpp"
#include "ExtractionDirectory.hpp"
#include "LinkedSource.hpp"
#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <format>
#include <iterator>
#include <map>
#include <utility>

#include <boost/scope/scope_exit.hpp>

#ifdef _WIN32
    #include <fcntl.h>
    #include <io.h>
#endif

namespace netdisk::utils::compression
{
    namespace fs = std::filesystem;
    namespace
    {
        using Path = fs::path;
        using Kind = ArchiveMember;
        [[noreturn]] void invalid()
        {
            throw std::invalid_argument("Unsupported archive link or changed source");
        }

        auto lessPath(const Path& a, const Path& b) -> bool
        {
#ifdef _WIN32
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
            return a < b;
#endif
        }
        struct FileInfo
        {
                std::string id_, version_;
                bool multiple_{};
                std::uint64_t size_{};
                detail::InputFile file_{nullptr, &std::fclose};
        };

        // Inspect the same no-follow handle that supplies the archive body.
        auto inspect(const Path& path, bool read, bool content = false) -> FileInfo
        {
            detail::ExtractionDirectory parent(path.parent_path(), false);
            FileInfo info;
            (void)content;
#ifdef _WIN32
            auto h = CreateFileW(path.c_str(), read ? GENERIC_READ : FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                throw std::system_error(GetLastError(), std::system_category());
            boost::scope::scope_exit close(
                [&]
                {
                    if (h != INVALID_HANDLE_VALUE)
                        CloseHandle(h);
                });
            BY_HANDLE_FILE_INFORMATION s{};
            if (!GetFileInformationByHandle(h, &s))
                throw std::system_error(GetLastError(), std::system_category());
            if (s.dwFileAttributes &
                (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT))
                invalid();
            info.multiple_ = s.nNumberOfLinks > 1;
            info.size_ = (static_cast<std::uint64_t>(s.nFileSizeHigh) << 32) | s.nFileSizeLow;
            if (auto key = filesystem::fileIdentity(h))
                info.id_ = std::move(*key);
            else
            {
                if (info.multiple_)
                    invalid();
                info.id_ = std::format("{}:{}:{}", s.dwVolumeSerialNumber, s.nFileIndexHigh,
                                       s.nFileIndexLow);
            }
            info.version_ =
                info.id_ + std::format(":{}:{}:{}:{}:{}:{}", s.ftCreationTime.dwHighDateTime,
                                       s.ftCreationTime.dwLowDateTime, s.nFileSizeHigh,
                                       s.nFileSizeLow, s.ftLastWriteTime.dwHighDateTime,
                                       s.ftLastWriteTime.dwLowDateTime);
            if (content)
            {
                FILE_BASIC_INFO basic{};
                if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic)))
                    throw std::system_error(GetLastError(), std::system_category());
                info.version_ += std::format(":{}", basic.ChangeTime.QuadPart);
            }
            if (read)
            {
                int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY);
                if (fd < 0)
                    throw std::system_error(errno, std::generic_category());
                h = INVALID_HANDLE_VALUE;
                info.file_.reset(_fdopen(fd, "rb"));
                if (!info.file_)
                {
                    _close(fd);
                    invalid();
                }
            }
#else
            boost::scope::unique_fd fd(::openat(parent.descriptor(), path.filename().c_str(),
                                                O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            if (!fd.allocated())
                throw std::system_error(errno, std::generic_category());
            struct stat s{};
            if (fstat(fd.get(), &s) || !S_ISREG(s.st_mode))
                invalid();
            info.multiple_ = s.st_nlink > 1;
            info.size_ = s.st_size;
            info.id_ = filesystem::fileIdentity(s);
            info.version_ =
                info.id_ + std::format(":{}:{}:{}:{}:{}", s.st_size, s.st_mtim.tv_sec,
                                       s.st_mtim.tv_nsec, s.st_ctim.tv_sec, s.st_ctim.tv_nsec);
            if (read)
            {
                info.file_.reset(fdopen(fd.get(), "rb"));
                if (!info.file_)
                    invalid();
                fd.release();
            }
#endif
            return info;
        }
        auto kind(const Path& path) -> Kind
        {
            const auto status = fs::symlink_status(path);
#ifdef _WIN32
            const auto attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
                throw std::system_error(GetLastError(), std::system_category());
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
                (!fs::is_symlink(status) || (attrs & FILE_ATTRIBUTE_DIRECTORY)))
                invalid();
#endif
            if (fs::is_symlink(status))
                return Kind::symbolic;
            if (fs::is_directory(status))
                return Kind::directory;
            if (fs::is_regular_file(status))
                return Kind::regular;
            invalid();
        }
        auto rawTarget(const Path& path) -> std::string
        {
            auto u8 = fs::read_symlink(path).generic_u8string();
            return {reinterpret_cast<const char*>(u8.data()), u8.size()};
        }
        void validName(const Path& path)
        {
            for (const auto& p : path)
                if (!filesystem::validUploadFileName(p) ||
                    p.native().find_first_of(Path("\\:").native()) != Path::string_type::npos)
                    invalid();
        }
    } // namespace

    auto contentVersion(const fs::path& path, std::uint64_t size) -> std::string
    {
        auto file = inspect(path, false, true);
        if (file.size_ != size || filesystem::reservedUploadPath(path))
            throw ContentChanged();
        return file.version_;
    }
    auto openContent(const fs::path& path, const std::string& version, std::uint64_t size)
        -> detail::InputFile
    {
        auto file = inspect(path, true, true);
        if (file.version_ != version || file.size_ != size || filesystem::reservedUploadPath(path))
            throw ContentChanged();
        return std::move(file.file_);
    }
    auto digestStep(const fs::path& path, const std::string& version, std::uint64_t size,
                    std::uint64_t& offset, Sha256& hash, std::stop_token stop) -> bool
    {
        if (offset >= size)
            throw ContentChanged();
        auto file = openContent(path, version, size);
        auto* in = file.get();
#ifdef _WIN32
        if (_fseeki64(in, static_cast<std::int64_t>(offset), SEEK_SET))
#else
        if (fseeko(in, static_cast<off_t>(offset), SEEK_SET))
#endif
            throw std::system_error(errno, std::generic_category());
        std::string block(256 * 1024, '\0');
        for (unsigned i = 0; i < 32 && offset < size; ++i)
        {
            if (stop.stop_requested())
                return false;
            const auto n = std::min<std::uint64_t>(block.size(), size - offset);
            auto got = std::fread(block.data(), 1, n, in);
            offset += got;
            if (std::ferror(in))
                throw std::system_error(errno, std::generic_category());
            if (got != n)
                throw ContentChanged();
            hash.add(std::string_view(block.data(), got));
        }
        if (offset < size)
            return false;
        if (std::fgetc(in) != EOF || contentVersion(path, size) != version)
            throw ContentChanged();
        if (std::ferror(in))
            throw std::system_error(errno, std::generic_category());
        return true;
    }
    auto inspectArchiveFile(const ArchiveInput& input) -> ArchiveFileInfo
    {
        auto file = inspect(input.source_, true);
        if (input.member_ == Kind::regular && file.version_ != input.version_)
            throw LinkError("SOURCE_CHANGED", input.entry_name_);
        return {file.size_, std::move(file.id_), file.multiple_};
    }

    auto detail::verifySource(const ArchiveInput& input, bool read) -> InputFile
    {
        const auto& path = input.source_;
        if (input.member_ == Kind::symbolic)
        {
            ExtractionDirectory parent(path.parent_path(), false);
            if (kind(path) != Kind::symbolic || rawTarget(path) != input.version_)
                invalid();
        }
        else if (input.member_ == Kind::directory)
        {
            if (kind(path) != Kind::directory || archiveSourceVersion(path) != input.version_)
                invalid();
        }
        else
        {
            auto info = inspect(path, read, input.incremental_);
            if (info.version_ != input.version_ || filesystem::reservedUploadPath(path))
                invalid();
            return std::move(info.file_);
        }
        return {nullptr, &std::fclose};
    }

    auto planLinkedArchive(std::span<const ArchiveInput> roots, std::stop_token stop,
                           const ArchivePlanningObserver& observer) -> std::vector<ArchiveInput>
    {
        std::vector<ArchiveInput> entries;
        std::map<std::string, std::size_t> identities;
        std::map<Path, std::size_t, decltype(&lessPath)> names(&lessPath);
        std::size_t paths{}, budget{};
        auto check = [&]
        {
            if (stop.stop_requested())
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        };
        auto charge = [&](const Path& path)
        {
            paths += path.native().size() * sizeof(Path::value_type);
            if (paths > 64UZ * 1024 * 1024 || path.native().size() > 32767)
                throw ArchiveLimit("Link path limit");
        };
        auto add =
            [&](const Path& path, const Path& name, ArchiveLayout layout, bool explicit_source)
        {
            check();
            if ((existingArchiveRoot() && path == *existingArchiveRoot()) ||
                (fs::is_symlink(fs::symlink_status(path)) ? filesystem::protectedEntryName(path)
                                                          : filesystem::reservedUploadPath(path)))
            {
                if (explicit_source)
                    throw std::system_error(std::make_error_code(std::errc::permission_denied));
                return false;
            }
            validName(name);
            charge(name);
            budget +=
                512 + 3 * (path.native().size() + name.native().size()) * sizeof(Path::value_type);
            if (entries.size() >= 1000000 || budget > 256UZ * 1024 * 1024)
                throw ArchiveLimit("Link index limit");
            const auto index = entries.size();
            if (observer && index % 128 == 0)
                observer(false, index);
            if (!names.emplace(path, index).second)
                invalid();
            auto& e = entries.emplace_back(path, name, layout);
            e.member_ = kind(path);
            if (e.member_ == Kind::directory)
            {
                e.version_ = archiveSourceVersion(path);
                return true;
            }
            if (e.member_ == Kind::symbolic)
            {
                const auto target = fs::read_symlink(path);
                const auto u8 = target.generic_u8string();
                e.version_.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
                if (target.empty() || target.has_root_path() || !target.has_filename())
                    invalid();
                charge(target);
                // Resolve components without following intermediate links, including before '..'.
                auto dest = path.parent_path();
                for (auto it = target.begin(); it != target.end(); ++it)
                {
                    if (*it == ".")
                        continue;
                    if (*it == "..")
                    {
                        if (dest == dest.root_path())
                            invalid();
                        dest = dest.parent_path();
                    }
                    else
                    {
                        validName(*it);
                        dest /= *it;
                        if (std::next(it) != target.end() && kind(dest) != Kind::directory)
                            invalid();
                    }
                }
                e.target_ = dest;
            }
            else
            {
                auto info = inspect(path, false);
                e.linked_size_ = info.size_;
                e.version_ = std::move(info.version_);
                if (info.multiple_)
                {
                    const auto [it, added] = identities.emplace(info.id_, index);
                    if (!added)
                    {
                        const auto& first = entries[it->second];
                        if (first.version_ != e.version_)
                            invalid();
                        e.member_ = Kind::hard;
                        e.target_ = first.entry_name_;
                        charge(e.target_);
                    }
                }
            }
            return false;
        };
        for (const auto& root : roots)
        {
            if (!add(root.source_, root.entry_name_, root.layout_, true))
                continue;
            for (fs::recursive_directory_iterator it(root.source_), end; it != end; ++it)
            {
                const auto& path = it->path();
                if (!add(path, root.entry_name_ / path.lexically_relative(root.source_),
                         root.layout_, false))
                    it.disable_recursion_pending();
            }
        }
        if (observer)
            observer(true, entries.size());
        // Validate the complete graph before translating source paths to archive paths.
        for (auto& e : entries)
        {
            check();
            if (e.member_ != Kind::symbolic)
                continue;
            auto* target = &e;
            for (unsigned depth = 0; target->member_ == Kind::symbolic; ++depth)
            {
                auto it = names.find(target->target_);
                if (it == names.end())
                    throw LinkError("LINK_TARGET_NOT_SELECTED", e.entry_name_);
                if (depth >= max_link_depth)
                    throw LinkError("LINK_DEPTH_EXCEEDED", e.entry_name_);
                target = &entries[it->second];
                if (target == &e)
                    throw LinkError("LINK_CYCLE", e.entry_name_);
            }
            e.linked_size_ = target->linked_size_;
            if (target->member_ == Kind::directory)
                throw LinkError("UNSUPPORTED_LINK", e.entry_name_);
        }
        for (auto& e : entries)
        {
            check();
            if (e.member_ != Kind::symbolic)
                continue;
            const auto& dest = entries[names.at(e.target_)].entry_name_;
            e.target_ = dest.lexically_relative(e.entry_name_.parent_path());
            if (e.target_.empty())
                invalid();
            charge(e.target_);
        }
        return entries;
    }
} // namespace netdisk::utils::compression
