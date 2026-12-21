#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "ExtractionDirectory.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <cerrno>
#include <mutex>
#include <set>
#include <system_error>
#include <vector>

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#ifdef _WIN32
    #include <io.h>
    #include <sys/utime.h>
#endif

namespace netdisk::utils::compression
{
    namespace fs = std::filesystem;
    namespace
    {
        using Directory = detail::ExtractionDirectory;
        using Path = fs::path;
        constexpr std::size_t max_entries = 1000000;
        constexpr std::size_t max_paths = 64UZ * 1024 * 1024;
        constexpr std::uint64_t max_bytes = 1ULL << 40;
        struct Identity
        {
                std::uint64_t volume_, file_;
                auto operator==(const Identity&) const -> bool = default;
        };
        [[noreturn]] void conflict()
        {
            throw std::system_error(std::make_error_code(std::errc::file_exists));
        }
#ifdef _WIN32
        auto identity(HANDLE handle) -> Identity
        {
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle, &info))
                throw std::system_error(GetLastError(), std::system_category());
            if (info.dwFileAttributes &
                (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))
                conflict();
            return {info.dwVolumeSerialNumber,
                    (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
        }
#endif
        auto identify(const Directory& parent, const Path& name) -> std::optional<Identity>
        {
#ifdef _WIN32
            const auto path = parent.path() / name;
            auto handle = CreateFileW(
                path.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const auto code = GetLastError();
                if (code == ERROR_FILE_NOT_FOUND)
                    return {};
                throw std::system_error(code, std::system_category());
            }
            const std::unique_ptr<void, decltype(&CloseHandle)> close(handle, &CloseHandle);
            return identity(handle);
#else
            struct stat s{};
            if (fstatat(parent.descriptor(), name.c_str(), &s, AT_SYMLINK_NOFOLLOW))
            {
                if (errno == ENOENT)
                    return {};
                throw std::system_error(errno, std::generic_category());
            }
            if (!S_ISREG(s.st_mode))
                conflict();
            return Identity{static_cast<std::uint64_t>(s.st_dev), s.st_ino};
#endif
        }
        struct Less
        {
                auto operator()(const Path& a, const Path& b) const -> bool
                {
#ifdef _WIN32
                    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) ==
                           CSTR_LESS_THAN;
#else
                    return a < b;
#endif
                }
        };
        void checkDestination(const Path& path, const Path& reserved)
        {
            if (reserved.empty())
                return;
            auto it = path.begin();
            const Less less;
            for (const auto& part : reserved)
            {
                if (part.empty())
                    continue;
                if (it == path.end() || less(*it, part) || less(part, *it))
                    return;
                ++it;
            }
            throw InvalidArchive("Cannot extract into the download task directory");
        }
        struct Pending
        {
                Path relative_, stage_;
                std::optional<Identity> original_, created_;
        };
        void verify(const Directory& dir, const Pending& file)
        {
            const auto name = file.relative_.filename();
            if (!file.created_ || identify(dir, file.stage_) != file.created_)
                conflict();
            if (filesystem::reservedUploadPath(dir.path() / name))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
            const auto current = identify(dir, name);
            if (current != file.original_)
            {
                if (current && !file.original_)
                    throw ExistingFile("File already exists");
                conflict();
            }
        }
    } // namespace
    struct StagedExtraction::State
    {
            Directory root_;
            bool confirmed_;
            Path reserved_;
            std::vector<Pending> pending_;
            std::set<Path, Less> names_;
            std::uint64_t directories_{}, bytes_{}, published_{};
            std::size_t path_bytes_{};

            void remember(const Path& path)
            {
                if (!reserved_.empty())
                    checkDestination(root_.path() / path, reserved_);
                const auto length = path.native().size() * sizeof(Path::value_type);
                if (names_.size() >= max_entries || length > max_paths - path_bytes_ ||
                    path.native().size() > 32767)
                    throw ArchiveLimit("Archive metadata limit exceeded");
                for (const auto& part : path)
                    if (!filesystem::validUploadFileName(part) ||
                        filesystem::reservedUploadPath(part))
                        throw InvalidArchive("Invalid entry name");
                if (!names_.insert(path).second)
                    throw InvalidArchive("Duplicate archive entry");
                path_bytes_ += length;
            }
    };
    StagedExtraction::StagedExtraction(const Path& root, bool confirmed,
                                       const Path& protected_directory)
    {
        Path reserved;
        if (!protected_directory.empty())
        {
            reserved = fs::weakly_canonical(fs::absolute(protected_directory));
            checkDestination(fs::weakly_canonical(root), reserved);
        }
        state_ = std::make_unique<State>(Directory(root), confirmed, std::move(reserved));
    }
    StagedExtraction::~StagedExtraction()
    {
        for (const auto& f : state_->pending_)
        {
            if (!f.created_ || f.stage_.empty())
                continue;
            try
            {
                Directory parent(state_->root_, f.relative_.parent_path(), false);
                if (identify(parent, f.stage_) != f.created_)
                    continue;
#ifdef _WIN32
                DeleteFileW((parent.path() / f.stage_).c_str());
#else
                unlinkat(parent.descriptor(), f.stage_.c_str(), 0);
#endif
            }
            catch (...)
            {
                // Do not follow a replaced directory while cleaning up.
            }
        }
    }
    void StagedExtraction::directory(const Path& relative)
    {
        const auto name = relative.has_filename() ? relative : relative.parent_path();
        state_->remember(name);
        const Directory directory(state_->root_, name);
        ++state_->directories_;
    }
    auto StagedExtraction::open(const Path& relative)
        -> std::unique_ptr<std::FILE, decltype(&std::fclose)>
    {
        state_->remember(relative);
        Directory parent(state_->root_, relative.parent_path());
        auto target = identify(parent, relative.filename());
        if (target && !state_->confirmed_)
            throw ExistingFile("File already exists");
        const Path stage = ".netdisk-upload-" +
                           boost::uuids::to_string(boost::uuids::random_generator()()) + ".part";
        auto& entry = state_->pending_.emplace_back(relative, stage, target, std::nullopt);
        auto file = parent.replaceFile(stage, false);
#ifdef _WIN32
        entry.created_ = identity(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file.get()))));
#else
        struct stat s{};
        if (fstat(fileno(file.get()), &s))
            throw std::system_error(errno, std::generic_category());
        entry.created_ = Identity{static_cast<std::uint64_t>(s.st_dev), s.st_ino};
#endif
        return file;
    }
    void StagedExtraction::account(std::size_t count)
    {
        if (count > max_bytes - state_->bytes_)
            throw ArchiveLimit("Extraction limit exceeded");
        state_->bytes_ += count;
    }
    void StagedExtraction::finish(std::FILE* file, std::optional<std::int64_t> modified)
    {
        if (std::fflush(file) != 0)
            throw std::system_error(errno, std::generic_category());
        if (!modified)
            return;
#ifdef _WIN32
        __utimbuf64 times{*modified, *modified};
        (void)_futime64(_fileno(file), &times);
#else
        timespec times[2]{
            {                             0, UTIME_OMIT},
            {static_cast<time_t>(*modified),          0}
        };
        (void)futimens(fileno(file), times);
#endif
    }
    void StagedExtraction::publish(const std::function<void()>& check)
    {
        if (state_->names_.empty())
            throw InvalidArchive("Empty archive");
        for (const auto& file : state_->pending_)
        {
            check();
            Directory parent(state_->root_, file.relative_.parent_path(), false);
            verify(parent, file);
        }
        for (auto& file : state_->pending_)
        {
            check();
            Directory parent(state_->root_, file.relative_.parent_path(), false);
            std::lock_guard lock(filesystem::publicationMutex());
            verify(parent, file);
            check();
            const auto name = file.relative_.filename();
#ifdef _WIN32
            auto stage = parent.path() / file.stage_;
            if (!filesystem::publishUpload(stage, parent.path() / name, file.original_.has_value()))
                throw ExistingFile("File already exists");
#else
            const auto fd = parent.descriptor();
            if (file.original_)
            {
                if (renameat(fd, file.stage_.c_str(), fd, name.c_str()))
                    throw std::system_error(errno, std::generic_category());
            }
            else
            {
                if (linkat(fd, file.stage_.c_str(), fd, name.c_str(), 0))
                    throw std::system_error(errno, std::generic_category());
                if (unlinkat(fd, file.stage_.c_str(), 0))
                {
                    ++state_->published_;
                    throw std::system_error(errno, std::generic_category());
                }
            }
#endif
            file.stage_.clear();
            ++state_->published_;
        }
    }
    auto StagedExtraction::files() const -> std::uint64_t { return state_->pending_.size(); }
    auto StagedExtraction::directories() const -> std::uint64_t { return state_->directories_; }
    auto StagedExtraction::bytes() const -> std::uint64_t { return state_->bytes_; }
    auto StagedExtraction::published() const -> std::uint64_t { return state_->published_; }
} // namespace netdisk::utils::compression
