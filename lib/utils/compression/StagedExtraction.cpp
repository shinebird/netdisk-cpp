#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "ExtractionDirectory.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <vector>

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#ifdef _WIN32
    #include <fcntl.h>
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
        auto identity(HANDLE handle, bool symbolic = false) -> Identity
        {
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle, &info))
                throw std::system_error(GetLastError(), std::system_category());
            if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) ||
                bool(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != symbolic)
                conflict();
            return {info.dwVolumeSerialNumber,
                    (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
        }
#endif
        auto identify(const Directory& parent, const Path& name, bool symbolic = false)
            -> std::optional<Identity>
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
            return identity(handle, symbolic);
#else
            struct stat s{};
            if (fstatat(parent.descriptor(), name.c_str(), &s, AT_SYMLINK_NOFOLLOW))
            {
                if (errno == ENOENT)
                    return {};
                throw std::system_error(errno, std::generic_category());
            }
            if (symbolic ? !S_ISLNK(s.st_mode) : !S_ISREG(s.st_mode))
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
        [[noreturn]] void changed(bool compare)
        {
            if (compare)
                throw ComparisonFailure("DESTINATION_CHANGED");
            conflict();
        }
        auto readRegular(const Directory& source, const Path& name, Identity expected, bool compare)
        {
            const auto fail = [compare]
            {
                if (compare)
                    throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
                conflict();
            };
            std::unique_ptr<std::FILE, decltype(&std::fclose)> input(nullptr, &std::fclose);
#ifdef _WIN32
            auto h = CreateFileW((source.path() / name).c_str(), GENERIC_READ,
                                 compare ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
                                         : FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                const auto error = GetLastError();
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                    changed(compare);
                fail();
            }
            std::unique_ptr<void, decltype(&CloseHandle)> guard(h, &CloseHandle);
            if (identity(h) != expected)
                changed(compare);
            auto fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY);
            if (fd < 0)
                fail();
            guard.release();
            input.reset(_fdopen(fd, "rb"));
            if (!input)
            {
                _close(fd);
                fail();
            }
#else
            boost::scope::unique_fd fd(openat(source.descriptor(), name.c_str(),
                                              O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
            struct stat st{};
            if (!fd.allocated() && (errno == ENOENT || errno == ELOOP))
                changed(compare);
            if (!fd.allocated() || fstat(fd.get(), &st) || !S_ISREG(st.st_mode))
                fail();
            if (Identity{static_cast<std::uint64_t>(st.st_dev), st.st_ino} != expected)
                changed(compare);
            input.reset(fdopen(fd.get(), "rb"));
            if (!input)
                fail();
            fd.release();
#endif
            return input;
        }

        struct Version
        {
                std::uint64_t size_;
                std::int64_t modified_, changed_;
                auto operator==(const Version&) const -> bool = default;
        };
        auto version(std::FILE* file) -> Version
        {
#ifdef _WIN32
            const auto h = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
            FILE_BASIC_INFO info{};
            LARGE_INTEGER length{};
            if (!GetFileInformationByHandleEx(h, FileBasicInfo, &info, sizeof(info)) ||
                !GetFileSizeEx(h, &length))
                throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
            return {static_cast<std::uint64_t>(length.QuadPart), info.LastWriteTime.QuadPart,
                    info.ChangeTime.QuadPart};
#else
            struct stat st{};
            if (fstat(fileno(file), &st))
                throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
            auto stamp = [](timespec ts)
            { return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec; };
    #ifdef __APPLE__
            return {static_cast<std::uint64_t>(st.st_size), stamp(st.st_mtimespec),
                    stamp(st.st_ctimespec)};
    #else
            return {static_cast<std::uint64_t>(st.st_size), stamp(st.st_mtim), stamp(st.st_ctim)};
    #endif
#endif
        }
        void writeBlock(std::FILE* file, std::span<const char> data)
        {
            if (std::fwrite(data.data(), 1, data.size(), file) != data.size())
                throw std::system_error(errno, std::generic_category(), "Write extracted file");
        }
        void checkStop(std::stop_token stop)
        {
            if (stop.stop_requested())
                throw std::runtime_error("Extraction stopped");
        }
        struct Pending
        {
                Path relative_, stage_;
                std::optional<Identity> original_, created_;
                bool symbolic_{};
                std::optional<std::size_t> target_;
                bool skipped_{};
                bool retained_{}, closed_{};
                std::optional<Version> held_version_;
                std::uint64_t size_{};
                std::optional<Version> version_;
        };
        void verify(const Directory& dir, const Pending& file)
        {
            const auto name = file.relative_.filename();
            if (!file.skipped_ &&
                (!file.created_ || identify(dir, file.stage_, file.symbolic_) != file.created_))
                conflict();
            if (file.held_version_)
            {
                auto input = readRegular(dir, file.stage_, *file.created_, false);
                if (version(input.get()) != *file.held_version_)
                    conflict();
            }
            if (filesystem::reservedUploadPath(dir.path() / name))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
            if (file.version_)
            {
                auto input = readRegular(dir, name, *file.original_, true);
                if (version(input.get()) != file.version_)
                    changed(true);
                return;
            }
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
            ArchiveConflictPolicy conflict_;
            Path reserved_;
            std::vector<Pending> pending_;
            struct Link
            {
                    Path name_, target_;
                    bool symbolic_;
                    std::optional<Identity> original_;
            };
            std::vector<Link> links_;
            ArchiveLinks mode_{};
            bool prepared_{};
            std::size_t files_{};
            std::set<Path, Less> names_;
            std::uint64_t directories_{}, bytes_{}, published_{};
            std::size_t path_bytes_{};
            ArchiveSkipStats skipped_;
            std::uint64_t compared_{}, matched_{};
            std::optional<Sha256> hash_;
            std::function<void(const ArchiveStage&)> opened_;
            std::optional<Sha256> checkpoint_hash_;
            std::string patch_digest_;
            std::unique_ptr<std::array<char, 64 * 1024>> buffer_;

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
    StagedExtraction::StagedExtraction(const Path& root, ArchiveConflictPolicy policy,
                                       const Path& protected_directory, ArchiveLinks links)
    {
        if (!validConflictPolicy(policy, links))
            throw InvalidArchive("Cannot skip and preserve links");
        Path reserved;
        if (!protected_directory.empty())
        {
            reserved = fs::weakly_canonical(fs::absolute(protected_directory));
            checkDestination(fs::weakly_canonical(root), reserved);
        }
        state_ = std::make_unique<State>(Directory(root), policy, std::move(reserved));
        state_->mode_ = links;
        state_->skipped_.policy_ = policy;
    }
    StagedExtraction::~StagedExtraction()
    {
        for (const auto& f : state_->pending_)
        {
            if (f.retained_ || !f.created_ || f.stage_.empty())
                continue;
            try
            {
                Directory parent(state_->root_, f.relative_.parent_path(), false);
                if (identify(parent, f.stage_, f.symbolic_) != f.created_)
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
    namespace
    {
        auto directoryKey(const Directory& d) -> std::string;
        auto identityText(Identity id) -> std::string;
        auto createStage(const Directory& parent, Pending& entry,
                         const std::function<void(const ArchiveStage&)>& opened)
        {
            entry.stage_ = ".netdisk-upload-" +
                           boost::uuids::to_string(boost::uuids::random_generator()()) + ".part";

#ifdef _WIN32
            if (opened)
            {
                // Keep a new, empty stage delete-pending while its ownership is not yet durable.
                // A killed receiver cannot run the normal destructor in this window.
                const auto path = parent.path() / entry.stage_;
                auto handle = CreateFileW(
                    path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE, FILE_SHARE_READ,
                    nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (handle == INVALID_HANDLE_VALUE)
                    throw std::system_error(static_cast<int>(GetLastError()),
                                            std::system_category(), "Create archive stage");
                std::unique_ptr<void, decltype(&CloseHandle)> guard(handle, &CloseHandle);
                entry.created_ = identity(handle);
                auto pending = [&](BOOLEAN remove)
                {
                    FILE_DISPOSITION_INFO info{remove};
                    if (!SetFileInformationByHandle(handle, FileDispositionInfo, &info,
                                                    sizeof(info)))
                        throw std::system_error(static_cast<int>(GetLastError()),
                                                std::system_category(), "Protect archive stage");
                };
                pending(TRUE);
                opened({entry.relative_,
                        entry.stage_,
                        identityText(*entry.created_),
                        directoryKey(parent),
                        {},
                        0});
                pending(FALSE);
                const auto fd =
                    _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_WRONLY | _O_BINARY);
                if (fd < 0)
                    throw std::system_error(errno, std::generic_category());
                guard.release();
                auto* stream = _fdopen(fd, "wb");
                if (!stream)
                {
                    const auto err = errno;
                    _close(fd);
                    throw std::system_error(err, std::generic_category());
                }
                return std::unique_ptr<std::FILE, decltype(&std::fclose)>{stream, &std::fclose};
            }
#endif
            auto file = parent.replaceFile(entry.stage_, false);
#ifdef _WIN32
            entry.created_ =
                identity(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file.get()))));
#else
            struct stat s{};
            if (fstat(fileno(file.get()), &s))
                throw std::system_error(errno, std::generic_category());
            entry.created_ = Identity{static_cast<std::uint64_t>(s.st_dev), s.st_ino};
#endif
            if (opened)
                opened({entry.relative_,
                        entry.stage_,
                        identityText(*entry.created_),
                        directoryKey(parent),
                        {},
                        0});
            return file;
        }
    } // namespace
    auto StagedExtraction::open(const Path& relative, std::optional<std::uint64_t> size)
        -> ExtractionFile
    {
        state_->remember(relative);
        Directory parent(state_->root_, relative.parent_path());
        if (state_->opened_)
        {
            state_->checkpoint_hash_.emplace();
            state_->patch_digest_.clear();
        }
        auto target = identify(parent, relative.filename());
        if (target && state_->conflict_ == ArchiveConflictPolicy::error)
            throw ExistingFile("File already exists");
        auto& entry = state_->pending_.emplace_back(relative, Path{}, target, std::nullopt);
        ++state_->files_;
        if (target && state_->conflict_ == ArchiveConflictPolicy::skip)
        {
            entry.skipped_ = true;
            ++state_->skipped_.files_;
            return {.action_ = EntryAction::skip};
        }
        if (target && comparesExisting(state_->conflict_))
        {
            auto input = readRegular(parent, relative.filename(), *target, true);
            entry.version_ = version(input.get());
            if (!size || *size == entry.version_->size_)
            {
                state_->matched_ = 0;
                if (state_->conflict_ == ArchiveConflictPolicy::overwrite_if_different)
                    state_->hash_.emplace();
                if (!state_->buffer_)
                    state_->buffer_ = std::make_unique_for_overwrite<std::array<char, 64 * 1024>>();
                return {std::move(input), EntryAction::compare};
            }
            if (state_->conflict_ == ArchiveConflictPolicy::skip_identical)
                throw ComparisonFailure("DESTINATION_CONTENT_MISMATCH");
        }
        return {createStage(parent, entry, state_->opened_)};
    }

    auto StagedExtraction::reconstruct(const Path& relative, const delta::DeltaPlan& plan,
                                       const ArchiveSource& read,
                                       const ExtractionProgress& progress) -> ExtractionFile
    {
        if (state_->opened_)
        {
            state_->checkpoint_hash_.reset();
            state_->patch_digest_ = plan.digest_;
        }
        if (state_->conflict_ != ArchiveConflictPolicy::overwrite_if_different ||
            state_->mode_ != ArchiveLinks::off)
            throw InvalidArchive("Invalid delta policy");
        state_->remember(relative);
        Directory parent(state_->root_, relative.parent_path(), false);
        const auto name = relative.filename();
        auto target = identify(parent, name);
        if (!target)
            throw ComparisonFailure("DESTINATION_CHANGED");
        auto input = readRegular(parent, name, *target, true);
        auto& entry = state_->pending_.emplace_back(relative, Path{}, target, std::nullopt);
        entry.version_ = version(input.get());
        if (entry.version_->size_ != plan.base_size_)
            throw ComparisonFailure("DESTINATION_CHANGED");
        ++state_->files_;
        ExtractionFile result{createStage(parent, entry, state_->opened_)};
        Sha256 hash;
        std::uint64_t written{}, literal{};
        auto report = [&]
        {
            if (progress.update_)
                progress.update_(relative, static_cast<std::int64_t>(plan.size_), written);
        };
        report();
        std::vector<char> buffer(256 * 1024);
        for (auto& op : plan.ops_)
        {
            checkStop(progress.stop_);
            if (op.copy_)
                delta::seek(input.get(), op.offset_);
            for (auto left = op.length_; left;)
            {
                checkStop(progress.stop_);
                auto n = std::min<std::uint64_t>(left, buffer.size());
                if (op.copy_)
                {
                    if (std::fread(buffer.data(), 1, n, input.get()) != n)
                        throw ComparisonFailure("DESTINATION_CHANGED");
                }
                else
                {
                    auto got = read(std::span(buffer).first(n));
                    if (!got || got > n)
                        throw InvalidArchive("Truncated delta member");
                    n = got;
                    literal += n;
                }
                if (n > plan.size_ - written)
                    throw InvalidArchive("Excess delta data");
                account(n);
                writeBlock(result.file_.get(), std::span(buffer).first(n));
                hash.add({buffer.data(), n});
                written += n;
                left -= n;
                report();
            }
        }
        if (read(buffer) || written != plan.size_ || literal != plan.literal_ ||
            hash.digest() != plan.digest_)
            throw InvalidArchive("DELTA_INTEGRITY_MISMATCH");
        if (version(input.get()) != entry.version_)
            throw ComparisonFailure("DESTINATION_CHANGED");
        return result;
    }
    void StagedExtraction::consume(ExtractionFile& entry, std::span<const char> block,
                                   std::stop_token stop)
    {
        if (state_->checkpoint_hash_)
            state_->checkpoint_hash_->add({block.data(), block.size()});
        account(block.size());
        if (entry.action_ == EntryAction::skip)
            return;
        while (entry.action_ == EntryAction::compare && !block.empty())
        {
            checkStop(stop);
            auto& buffer = *state_->buffer_;
            const auto n = std::min(block.size(), buffer.size());
            const auto read = std::fread(buffer.data(), 1, n, entry.file_.get());
            if (std::ferror(entry.file_.get()) || (read < n && !std::feof(entry.file_.get())))
                throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
            state_->compared_ += read;
            if (read != n || std::memcmp(buffer.data(), block.data(), n))
            {
                promote(entry, stop);
                break;
            }
            if (state_->hash_)
                state_->hash_->add({block.data(), n});
            state_->matched_ += n;
            block = block.subspan(n);
        }
        if (!block.empty())
            writeBlock(entry.file_.get(), block);
    }

    void StagedExtraction::complete(ExtractionFile& entry, std::stop_token stop)
    {
        if (!comparesExisting(state_->conflict_))
            return;
        checkStop(stop);
        auto& pending = state_->pending_.back();
        if (entry.action_ == EntryAction::compare)
        {
            auto* file = entry.file_.get();
            const auto extra = std::fgetc(file);
            if (std::ferror(file))
                throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
            if (version(file) != pending.version_)
                changed(true);
            if (extra != EOF)
                promote(entry, stop);
            else
            {
                pending.skipped_ = true;
                entry.file_.reset();
                entry.action_ = EntryAction::skip;
                ++state_->skipped_.files_;
                state_->skipped_.bytes_ += pending.size_;
                return;
            }
        }
        auto& count = pending.original_ ? state_->skipped_.replaced_ : state_->skipped_.created_;
        ++count.files_;
        count.bytes_ += pending.size_;
    }
    auto StagedExtraction::compared() const -> std::uint64_t { return state_->compared_; }

    void StagedExtraction::promote(ExtractionFile& entry, std::stop_token stop)
    {
        auto& pending = state_->pending_.back();
        auto* input = entry.file_.get();
        if (version(input) != pending.version_)
            changed(true);
        if (state_->conflict_ != ArchiveConflictPolicy::overwrite_if_different)
            throw ComparisonFailure("DESTINATION_CONTENT_MISMATCH");
        Directory parent(state_->root_, pending.relative_.parent_path(), false);
        auto output = createStage(parent, pending, state_->opened_);
        // Only the matched prefix precedes the current block. Verify it again while copying.
        if (state_->matched_)
        {
            if (std::fseek(input, 0, SEEK_SET))
                throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
            Sha256 copied;
            auto& buffer = *state_->buffer_;
            for (auto left = state_->matched_; left;)
            {
                checkStop(stop);
                const auto n =
                    static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), left));
                if (std::fread(buffer.data(), 1, n, input) != n)
                    throw ComparisonFailure("DESTINATION_COMPARE_FAILED");
                copied.add({buffer.data(), n});
                writeBlock(output.get(), {buffer.data(), n});
                left -= n;
            }
            if (copied.digest() != state_->hash_->digest())
                changed(true);
        }
        if (version(input) != pending.version_)
            changed(true);
        entry.file_ = std::move(output);
        entry.action_ = EntryAction::write;
    }
    auto StagedExtraction::skipped() const -> std::optional<ArchiveSkipStats>
    {
        if (skipsExisting(state_->conflict_))
            return state_->skipped_;
        return std::nullopt;
    }
    void StagedExtraction::account(std::size_t count)
    {
        if (count > max_bytes - state_->bytes_)
            throw ArchiveLimit("Extraction limit exceeded");
        state_->bytes_ += count;
        auto& file = state_->pending_.back();
        file.size_ += count;
        if (file.skipped_)
            state_->skipped_.bytes_ += count;
    }
    void StagedExtraction::finish(std::FILE* file, std::optional<std::int64_t> modified)
    {
        if (std::fflush(file) != 0)
            throw std::system_error(errno, std::generic_category());
        if (state_->opened_)
        {
#ifdef _WIN32
            if (_commit(_fileno(file)))
#else
            if (::fsync(fileno(file)))
#endif
                throw std::system_error(errno, std::generic_category(), "Sync archive checkpoint");
        }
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
    namespace
    {
        auto identityText(Identity id) -> std::string
        {
            return std::to_string(id.volume_) + "-" + std::to_string(id.file_);
        }
        auto directoryKey(const Directory& d) -> std::string
        {
#ifdef _WIN32
            auto h = CreateFileW(
                d.path().c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                conflict();
            std::unique_ptr<void, decltype(&CloseHandle)> guard(h, &CloseHandle);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h, &info) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                conflict();
            return identityText({info.dwVolumeSerialNumber,
                                 (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow});
#else
            struct stat s{};
            if (fstat(d.descriptor(), &s))
                conflict();
            return identityText({static_cast<std::uint64_t>(s.st_dev), s.st_ino});
#endif
        }
        void validateStage(const ArchiveStage& f)
        {
            if (f.relative_.empty() || f.relative_.has_root_path() || f.stage_.has_parent_path() ||
                f.stage_.has_root_path())
                conflict();
            for (const auto& part : f.relative_)
                if (!filesystem::validUploadFileName(part))
                    conflict();
            auto s = f.stage_.string();
            if (s.size() != 57 || !s.starts_with(".netdisk-upload-") || !s.ends_with(".part") ||
                s.substr(16, 36).find_first_not_of("0123456789abcdef-") != std::string::npos)
                conflict();
        }
        auto checkIdentity(const Directory& dir, const ArchiveStage& f) -> std::optional<Identity>
        {
            auto actual = identify(dir, f.stage_);
            if (directoryKey(dir) != f.parent_ ||
                (actual && (identityText(*actual) != f.identity_ ||
                            fs::hard_link_count(dir.path() / f.stage_) != 1)))
                conflict();
            return actual;
        }
    } // namespace
    void StagedExtraction::enableCheckpoints(std::function<void(const ArchiveStage&)> opened)
    {
        state_->opened_ = std::move(opened);
    }
    auto StagedExtraction::completedFile() const -> std::optional<ArchiveStage>
    {
        auto& p = state_->pending_.back();
        if (!p.created_ || p.stage_.empty() || p.skipped_)
            return {};
        Directory dir(state_->root_, p.relative_.parent_path(), false);
        verify(dir, p);
        auto digest =
            state_->checkpoint_hash_ ? state_->checkpoint_hash_->digest() : state_->patch_digest_;
        state_->checkpoint_hash_.reset();
        if (digest.size() != 32)
            conflict();
        auto file = readRegular(dir, p.stage_, *p.created_, false);
        p.held_version_ = version(file.get());
        if (p.held_version_->size_ != p.size_)
            conflict();
        p.closed_ = true;
        return ArchiveStage{p.relative_,       p.stage_,          identityText(*p.created_),
                            directoryKey(dir), std::move(digest), p.size_};
    }
    void StagedExtraction::retain(std::size_t count) noexcept
    {
        for (auto it = state_->pending_.rbegin(); it != state_->pending_.rend() && count; ++it)
        {
            if (!it->closed_ || it->skipped_ || it->stage_.empty())
                continue;
            it->retained_ = true;
            --count;
        }
    }
    auto verifyStage(const Path& root, const ArchiveStage& f, std::stop_token stop) -> bool
    {
        validateStage(f);
        Directory dir(root / f.relative_.parent_path(), false);
        auto id = checkIdentity(dir, f);
        if (!id)
            return false;
        auto input = readRegular(dir, f.stage_, *id, false);
        auto initial = version(input.get());
        if (initial.size_ != f.size_)
            return false;
        std::array<char, 65536> buf;
        Sha256 hash;
        while (auto n = std::fread(buf.data(), 1, buf.size(), input.get()))
        {
            checkStop(stop);
            hash.add({buf.data(), n});
        }
        if (std::ferror(input.get()) || version(input.get()) != initial)
            conflict();
        return f.digest_ == hash.digest();
    }
    void removeStage(const Path& root, const ArchiveStage& f)
    {
        validateStage(f);
        Directory dir(root / f.relative_.parent_path(), false);
        if (!checkIdentity(dir, f))
            return;
#ifdef _WIN32
        if (!DeleteFileW((dir.path() / f.stage_).c_str()))
            conflict();
#else
        if (unlinkat(dir.descriptor(), f.stage_.c_str(), 0))
            conflict();
#endif
    }
    void StagedExtraction::restore(const ArchiveStage& f, std::stop_token stop)
    {
        state_->remember(f.relative_);
        Directory dir(state_->root_, f.relative_.parent_path(), false);
        auto id = checkIdentity(dir, f);
        if (!id)
            conflict();
        auto file = readRegular(dir, f.stage_, *id, false);
        auto initial = version(file.get());
        if (!verifyStage(state_->root_.path(), f, stop) || version(file.get()) != initial)
            conflict();
        auto old = identify(dir, f.relative_.filename());
        auto& p = state_->pending_.emplace_back(f.relative_, f.stage_, old, id);
        p.retained_ = true;
        p.held_version_ = initial;
        p.size_ = f.size_;
        if (old)
        {
            auto in = readRegular(dir, f.relative_.filename(), *old, true);
            p.version_ = version(in.get());
        }
    }

    auto StagedExtraction::acceptsLinks() const -> bool
    {
        return state_->mode_ != ArchiveLinks::off;
    }

    void StagedExtraction::link(const Path& name, const Path& target, bool symbolic)
    {
        if (!acceptsLinks() || target.empty() || !target.has_filename() || target.has_root_path())
            throw InvalidArchive("Invalid archive link");
        auto& s = *state_;
        s.remember(name);
        const auto length = target.native().size() * sizeof(Path::value_type);
        if (length > max_paths - s.path_bytes_ || target.native().size() > 32767)
            throw ArchiveLimit("Archive link metadata limit exceeded");
        s.path_bytes_ += length;
        Path resolved = symbolic ? name.parent_path() : Path{};
        bool descending = false;
        for (const auto& part : target)
        {
            if (part == ".")
                continue;
            if (part == ".." && symbolic && !descending && !resolved.empty())
            {
                resolved = resolved.parent_path();
                continue;
            }
            if (!filesystem::validUploadFileName(part) ||
                part.native().find_first_of(Path("\\:").native()) != Path::string_type::npos ||
                filesystem::reservedUploadPath(part))
                throw InvalidArchive("Invalid link target");
            resolved /= part;
            descending = true;
        }
        if (!descending)
            throw InvalidArchive("Missing link target");
        Directory parent(s.root_, name.parent_path());
        auto original = identify(parent, name.filename());
        if (original && s.conflict_ != ArchiveConflictPolicy::overwrite)
            throw ExistingFile("File already exists");
        s.links_.push_back({name, std::move(resolved), symbolic, original});
    }

    namespace
    {
        auto unsupportedLink(std::error_code ec) -> bool
        {
#ifdef _WIN32
            return ec.value() == ERROR_PRIVILEGE_NOT_HELD || ec.value() == ERROR_NOT_SUPPORTED ||
                   ec.value() == ERROR_INVALID_FUNCTION || ec.value() == ERROR_NOT_SAME_DEVICE ||
                   ec.value() == ERROR_TOO_MANY_LINKS;
#else
            return ec == std::errc::operation_not_supported ||
                   ec == std::errc::function_not_supported || ec == std::errc::cross_device_link ||
                   ec == std::errc::too_many_links || ec == std::errc::operation_not_permitted;
#endif
        }
        auto stageLink(const Directory& parent, const Path& name, const Directory& source,
                       const Path& target, bool symbolic) -> std::error_code
        {
#ifdef _WIN32
            const auto path = parent.path() / name;
            if (symbolic)
            {
                if (CreateSymbolicLinkW(path.c_str(), target.c_str(),
                                        SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
                    return {};
                if (GetLastError() == ERROR_INVALID_PARAMETER &&
                    CreateSymbolicLinkW(path.c_str(), target.c_str(), 0))
                    return {};
            }
            else if (CreateHardLinkW(path.c_str(), (source.path() / target).c_str(), nullptr))
                return {};
            return {static_cast<int>(GetLastError()), std::system_category()};
#else
            if ((symbolic ? symlinkat(target.c_str(), parent.descriptor(), name.c_str())
                          : linkat(source.descriptor(), target.c_str(), parent.descriptor(),
                                   name.c_str(), 0)) == 0)
                return {};
            return {errno, std::generic_category()};
#endif
        }
        void copyStage(const Directory& parent, Pending& file, const Directory& source,
                       const Pending& original, const std::function<void()>& check)
        {
            auto input = readRegular(source, original.stage_, original.created_.value(), false);
            auto output = parent.replaceFile(file.stage_, false);
#ifdef _WIN32
            file.created_ =
                identity(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(output.get()))));
#else
            if (fstat(fileno(output.get()), &st))
                conflict();
            file.created_ = Identity{static_cast<std::uint64_t>(st.st_dev), st.st_ino};
#endif
            std::array<char, 65536> buffer;
            for (auto remaining = original.size_; remaining;)
            {
                check();
                auto count = std::min<std::uint64_t>(remaining, buffer.size());
                if (fread(buffer.data(), 1, count, input.get()) != count ||
                    fwrite(buffer.data(), 1, count, output.get()) != count)
                    throw std::runtime_error("Link copy failed");
                remaining -= count;
            }
            if (fgetc(input.get()) != EOF || ferror(input.get()) || fclose(output.release()))
                throw std::runtime_error("Cannot finish link copy");
        }
    } // namespace

    auto StagedExtraction::prepareLinks(const std::function<void()>& check) -> ArchiveLinkStats
    {
        auto& s = *state_;
        if (!acceptsLinks() || s.prepared_)
            throw InvalidArchive("Unexpected link preparation");
        ArchiveLinkStats stats;
        // Each resolved dependency precedes its aliases. Never look up a target on disk by archive
        // name.
        std::map<Path, std::size_t, Less> files;
        for (std::size_t i = 0; i < s.files_; ++i)
            files.emplace(s.pending_[i].relative_, i);
        std::vector<std::size_t> regular(s.files_), depth(s.files_);
        for (std::size_t i = 0; i < s.files_; ++i)
            regular[i] = i;
        std::vector<bool> done(s.links_.size());
        std::size_t left = s.links_.size();
        for (unsigned pass = 0; left && pass <= max_link_depth; ++pass)
        {
            const auto before = left;
            for (std::size_t i = 0; i < s.links_.size(); ++i)
            {
                if (done[i])
                    continue;
                check();
                const auto& link = s.links_[i];
                if (link.symbolic_ != (pass != 0))
                    continue;
                const auto it = files.find(link.target_);
                if (it == files.end())
                    continue;
                const auto index = it->second;
                if ((!link.symbolic_ && index >= s.files_) || depth[index] >= max_link_depth)
                    throw InvalidArchive("Invalid archive link chain");
                regular.push_back(regular.at(index));
                depth.push_back(depth.at(index) + link.symbolic_);
                files.emplace(link.name_, s.pending_.size());
                Path temp = ".netdisk-upload-" +
                            boost::uuids::to_string(boost::uuids::random_generator()()) + ".part";
                auto& item = s.pending_.emplace_back(link.name_, std::move(temp), link.original_,
                                                     std::nullopt);
                item.target_ = index;
                item.symbolic_ = link.symbolic_;
                done[i] = true;
                --left;
            }
            if (pass && left == before)
                break;
        }
        if (left)
            throw InvalidArchive("Missing or cyclic archive link target");
        for (auto& link : s.links_)
        {
            check();
            Directory parent(s.root_, link.name_.parent_path(), false);
            if (identify(parent, link.name_.filename()) != link.original_)
                conflict();
        }
        for (std::size_t i = s.files_; i < s.pending_.size(); ++i)
        {
            check();
            auto& file = s.pending_[i];
            const auto& original = s.pending_[regular[i]];
            const auto& target = s.pending_[*file.target_];
            Directory parent(s.root_, file.relative_.parent_path(), false);
            Directory source(s.root_, original.relative_.parent_path(), false);
            verify(source, original);
            const bool symbolic = file.symbolic_;
            ++(symbolic ? stats.symbolic_ : stats.hard_);
            const auto name =
                symbolic ? target.relative_.lexically_relative(file.relative_.parent_path())
                         : original.stage_;
            if (name.empty())
                throw InvalidArchive("Invalid archive link path");
            auto ec = stageLink(parent, file.stage_, source, name, symbolic);
            if (ec)
            {
                if (s.mode_ != ArchiveLinks::copy || !unsupportedLink(ec))
                    throw std::system_error(ec, "Cannot restore archive link");
                if (original.size_ > max_bytes - s.bytes_ - stats.copied_bytes_)
                    throw ArchiveLimit("Link copy limit");
                file.symbolic_ = false;
                copyStage(parent, file, source, original, check);
                ++(symbolic ? stats.copied_symbolic_ : stats.copied_hard_);
                stats.copied_bytes_ += original.size_;
            }
            else
            {
                file.created_ = identify(parent, file.stage_, symbolic);
                if (!file.created_ || (!symbolic && file.created_ != original.created_))
                    conflict();
            }
        }
        s.prepared_ = true;
        return stats;
    }

    void StagedExtraction::publish(const std::function<void()>& check)
    {
        if (acceptsLinks() && !state_->prepared_)
            throw InvalidArchive("Link validation required");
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
            if (file.skipped_)
                continue;
            check();
            auto dependency = file.target_;
            while (dependency)
            {
                const auto& target = state_->pending_.at(*dependency);
                Directory base(state_->root_, target.relative_.parent_path(), false);
                if (!target.stage_.empty() || identify(base, target.relative_.filename(),
                                                       target.symbolic_) != target.created_)
                    conflict();
                dependency = target.target_;
            }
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
                    if (!file.target_)
                        ++state_->published_;
                    throw std::system_error(errno, std::generic_category());
                }
            }
#endif
            file.stage_.clear();
            // publishedFiles uses the same unit as fileCount. All file bodies precede aliases.
            if (!file.target_)
                ++state_->published_;
        }
    }
    auto StagedExtraction::files() const -> std::uint64_t { return state_->files_; }
    auto StagedExtraction::directories() const -> std::uint64_t { return state_->directories_; }
    auto StagedExtraction::bytes() const -> std::uint64_t { return state_->bytes_; }
    auto StagedExtraction::published() const -> std::uint64_t { return state_->published_; }
} // namespace netdisk::utils::compression
