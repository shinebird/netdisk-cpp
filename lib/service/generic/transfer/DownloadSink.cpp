#include "netdisk-cpp/service/generic/transfer/DownloadSink.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <cerrno>
#include <format>
#include <limits>
#include <mutex>
#include <system_error>
#include <utility>

#ifdef _WIN32
    #include <fcntl.h>
    #include <io.h>
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace files = utils::filesystem;
    namespace
    {
        using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
        using repository::DownloadRecord;

        [[noreturn]] void ioFailure()
        {
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Local download file");
        }

        void check(bool condition, const char* message)
        {
            if (!condition)
                throw std::runtime_error(message);
        }

        auto target(const DownloadRecord& r) -> fs::path
        {
            const auto path = localPath(r.target_);
            check(path.is_absolute() && files::validUploadFileName(path.filename()) &&
                      !files::reservedUploadPath(path) &&
                      fs::canonical(path.parent_path()) == path.parent_path(),
                  "Invalid local destination");
            return path;
        }
        auto stage(const DownloadRecord& r) -> fs::path
        {
            return target(r).parent_path() / (".netdisk-download-" + r.task_ + ".part");
        }

        enum class Access
        {
            create,
            resume,
            inspect
        };
        auto openFile(const fs::path& path, Access access) -> File
        {
            const bool readOnly = access == Access::inspect;
            const bool create = access == Access::create;
#ifdef _WIN32
            const auto handle =
                CreateFileW(path.c_str(), readOnly ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                        "Open download file");
            int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle),
                                     _O_BINARY | (readOnly ? _O_RDONLY : _O_RDWR));
            if (fd < 0)
            {
                CloseHandle(handle);
                ioFailure();
            }
            auto* stream = _fdopen(fd, readOnly ? "rb" : "r+b");
            if (!stream)
            {
                _close(fd);
                ioFailure();
            }
#else
            const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (readOnly ? O_RDONLY : O_RDWR);
            int fd = ::open(path.c_str(), flags | (create ? O_CREAT | O_EXCL : 0), 0600);
            if (fd < 0)
                ioFailure();
            auto* stream = fdopen(fd, readOnly ? "rb" : "r+b");
            if (!stream)
            {
                ::close(fd);
                ioFailure();
            }
#endif
            return File(stream, std::fclose);
        }

        struct Identity
        {
                std::string id_;
                std::uint64_t size_;
        };
        auto inspect(const File& file, bool unique = true) -> Identity
        {
#ifdef _WIN32
            BY_HANDLE_FILE_INFORMATION info{};
            auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file.get())));
            check(
                GetFileType(handle) == FILE_TYPE_DISK &&
                    GetFileInformationByHandle(handle, &info) &&
                    !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT |
                                               FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) &&
                    (!unique || info.nNumberOfLinks == 1),
                "Unsafe local download file");
            return {std::format("{}:{}:{}@{}:{}", info.dwVolumeSerialNumber, info.nFileIndexHigh,
                                info.nFileIndexLow, info.ftCreationTime.dwHighDateTime,
                                info.ftCreationTime.dwLowDateTime),
                    (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow};
#else
            struct stat st{};
            check(!fstat(fileno(file.get()), &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
                      (!unique || st.st_nlink == 1),
                  "Unsafe local download file");
            return {std::format("{}:{}", st.st_dev, st.st_ino),
                    static_cast<std::uint64_t>(st.st_size)};
#endif
        }
        void sync(const File& file)
        {
            if (std::fflush(file.get()))
                ioFailure();
#ifdef _WIN32
            if (_commit(_fileno(file.get())))
                ioFailure();
#else
            if (fsync(fileno(file.get())))
                ioFailure();
#endif
        }
        void seekAndTrim(const File& file, std::uint64_t n)
        {
#ifdef _WIN32
            if (_fseeki64(file.get(), static_cast<__int64>(n), SEEK_SET) ||
                _chsize_s(_fileno(file.get()), static_cast<__int64>(n)))
                ioFailure();
#else
            if (fseeko(file.get(), static_cast<off_t>(n), SEEK_SET) ||
                ftruncate(fileno(file.get()), static_cast<off_t>(n)))
                ioFailure();
#endif
        }

        auto rebuild(const File& file, std::uint64_t size, std::stop_token stop) -> utils::Sha256
        {
            utils::Sha256 hash;
            auto block = std::make_unique_for_overwrite<char[]>(chunk_bytes);
            while (size)
            {
                check(!stop.stop_requested(), "Download stopped");
                auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size, chunk_bytes));
                if (std::fread(block.get(), 1, n, file.get()) != n)
                    ioFailure();
                hash.add({block.get(), n});
                size -= n;
            }
            return hash;
        }
        void removeStage(const DownloadRecord& r)
        {
            const auto path = stage(r);
            if (!fs::exists(fs::symlink_status(path)))
                return;
            check(inspect(openFile(path, Access::inspect)).id_ == r.identity_,
                  "Staging file changed");
            fs::remove(path);
        }
        auto basisVersion(const DownloadRecord& r) -> std::string
        {
            const auto path = target(r);
            if (!fs::exists(fs::symlink_status(path)))
                return {};
            check(!files::reservedUploadPath(path), "Reserved download basis");
            auto info = files::uploadSnapshot(path, true);
            check(info.has_value(), "Invalid download basis");
            return info->version();
        }
        void checkTarget(const DownloadRecord& r)
        {
            const auto path = target(r);
            if (!fs::exists(fs::symlink_status(path)))
                return;
            check(r.overwrite_, "File already exists");
            static_cast<void>(inspect(openFile(path, Access::inspect)));
        }
        // POSIX no-replace publication can leave both names after a crash.
        auto recoverPublication(const DownloadRecord& r, std::stop_token stop) -> bool
        {
            const auto dest = target(r);
            const auto temp = stage(r);
            const bool pending = fs::exists(fs::symlink_status(temp));
            if (pending && (!fs::exists(fs::symlink_status(dest)) || !fs::equivalent(dest, temp)))
                return false;
            auto file = openFile(dest, Access::inspect);
            const auto info = inspect(file, !pending);
            // On Windows a rename can inherit the recently deleted target's creation time.
            // Use the stable file ID plus a full digest only for an already published file.
            auto stable = [](std::string_view id) { return id.substr(0, id.find('@')); };
            check(stable(info.id_) == stable(r.identity_) && info.size_ == r.size_ &&
                      r.confirmed_ == r.size_ && r.digest_.size() == 32 && r.digest_ == r.prefix_ &&
                      (r.expected_.empty() || r.expected_ == r.digest_) &&
                      rebuild(file, r.size_, stop).digest() == r.digest_,
                  "Cannot confirm prior publication");
            if (pending)
            {
                check(fs::is_regular_file(fs::symlink_status(temp)) &&
                          fs::hard_link_count(temp) == 2,
                      "Unsafe staged link");
                fs::remove(temp);
            }
            return true;
        }
    } // namespace

    DownloadSink::~DownloadSink()
    {
        try
        {
            discard();
        }
        catch (...)
        {
        }
    }
    void DownloadSink::state(const char* value)
    {
        record_.state_ = value;
        if (journal_)
            journal_->save(record_);
    }
    void DownloadSink::prepareTarget(const fs::path& name)
    {
        auto& r = record_;
        check(files::validUploadFileName(name), "Invalid destination name");
        fs::create_directories(request_.destination_);
        const auto parent = fs::canonical(request_.destination_);
        if (!options_.state_dir_.empty() && fs::exists(options_.state_dir_))
            check(!fs::equivalent(parent, options_.state_dir_),
                  "Download into task directory is not allowed");
        r.task_ = newTaskId();
        r.server_ = options_.server_;
        r.username_ = options_.username_;
        r.remote_ = request_.source_;
        r.target_ = pathText(parent / name);
        r.expected_ = request_.expected_;
        check(r.expected_.empty() || r.expected_.size() == 32, "Invalid expected digest");
        r.overwrite_ = request_.confirmed_;
        if (request_.delta_ && !request_.archive_)
        {
            check(options_.mode_ != client::ResumeMode::off, "Delta requires resumable download");
            r.delta_.enabled_ = true;
            r.delta_.basis_ = basisVersion(r);
        }
        checkTarget(r);
        switch (options_.protocol_)
        {
        case client::Protocol::grpc:
            r.protocol_ = "grpc";
            break;
        case client::Protocol::http3:
            r.protocol_ = "http3";
            break;
        case client::Protocol::http3_auto:
            r.protocol_ = "http3-auto";
            break;
        default:
            r.protocol_ = "http";
            break;
        }
        r.grpc_port_ = options_.grpc_port_;
        if (options_.limit_)
            r.limit_ = *options_.limit_;
    }

    void DownloadSink::beginArchive(const std::string& filename)
    {
        check(request_.archive_ && !request_.destination_.empty() && request_.task_.empty() &&
                  request_.source_.empty() &&
                  files::validUploadFileName(localPath(request_.archive_->name_)),
              "Invalid archive destination");
        prepareTarget(localPath(filename));
        begin(0, {});
    }
    void DownloadSink::appendArchive(std::uint64_t offset, std::string_view block)
    {
        check(request_.archive_ && !journal_ && written_ == record_.size_ &&
                  block.size() <= std::numeric_limits<std::uint64_t>::max() - written_,
              "Invalid archive size");
        record_.size_ += block.size();
        append(offset, block);
    }
    void DownloadSink::discard()
    {
        if (!journal_ && !record_.identity_.empty() && record_.state_ != "DOWNLOADED")
        {
            file_.reset();
            removeStage(record_);
            record_.identity_.clear();
        }
    }
    void DownloadSink::prepare()
    {
        auto& r = record_;
        const auto stop = options_.stop_;
        check(!stop.stop_requested(), "Download stopped");
        if (!journal_ && request_.task_.empty())
        {
            check(!request_.source_.empty() && !request_.source_.contains('\0') &&
                      !request_.destination_.empty(),
                  "Missing download path");
            const auto& source = request_.source_;
            const bool absolute = source.starts_with('/') || source.starts_with("\\\\") ||
                                  (source.size() >= 3 && source[1] == ':' &&
                                   (source[2] == '/' || source[2] == '\\') &&
                                   ((source[0] >= 'a' && source[0] <= 'z') ||
                                    (source[0] >= 'A' && source[0] <= 'Z')));
            check(absolute, "Expected absolute remote file path");
            const auto sep = request_.source_.find_last_of("/\\");
            const auto name =
                localPath(request_.source_.substr(sep == std::string::npos ? 0 : sep + 1));
            prepareTarget(name);
            return;
        }
        else
        {
            if (!journal_)
                journal_ = std::make_unique<DownloadJournal>(options_.state_dir_, request_.task_);
            r = journal_->load();
            check(r.server_ == options_.server_ && r.username_ == options_.username_,
                  "Download owner mismatch");
            check(r.state_ != "STALE" && r.state_ != "FAILED",
                  "Discard failed task before downloading again");
            if (r.state_ == "PUBLISHING" && recoverPublication(r, stop))
            {
                journal_->erase();
                r.state_ = "DOWNLOADED";
                return;
            }
            checkTarget(r);
            file_ = openFile(stage(r), Access::resume);
            const auto info = inspect(file_);
            check(info.id_ == r.identity_ && info.size_ >= r.confirmed_,
                  "Staging file changed or too short");
            hash_ = rebuild(file_, r.confirmed_, stop);
            check(hash_.digest() == r.prefix_, "Local download prefix changed");
            written_ = r.confirmed_;
            if (r.state_ == "READY" || r.state_ == "PUBLISHING")
            {
                check(info.size_ == r.size_ && written_ == r.size_ && r.digest_ == r.prefix_ &&
                          (r.expected_.empty() || r.expected_ == r.digest_),
                      "Invalid completed download");
                publish();
                return;
            }
            check(!written_ || written_ < r.size_, "Missing final download status");
            seekAndTrim(file_, written_);
        }
        switch (options_.protocol_)
        {
        case client::Protocol::grpc:
            r.protocol_ = "grpc";
            break;
        case client::Protocol::http3:
            r.protocol_ = "http3";
            break;
        case client::Protocol::http3_auto:
            r.protocol_ = "http3-auto";
            break;
        default:
            r.protocol_ = "http";
            break;
        }
        r.grpc_port_ = options_.grpc_port_;
        if (options_.limit_)
            r.limit_ = *options_.limit_;
    }

    auto DownloadSink::signatures() -> FileDeltaQuery
    {
        auto& r = record_;
        FileDeltaQuery q{r.remote_, r.version_};
        check(basisVersion(r) == r.delta_.basis_, "Download basis changed");
        if (r.delta_.basis_.empty())
            return q;
        auto size = fs::file_size(target(r));
        if (size < utils::delta::min_size || size > utils::delta::max_size)
            return q;
        q.basis_size_ = size;
        auto version = utils::compression::contentVersion(target(r), size);
        basis_ = utils::compression::openContent(target(r), version, size);
        auto blocks = (size - 1) / utils::delta::blockSize(size) + 1;
        q.signatures_.reserve(blocks * utils::delta::signature_bytes);
        for (std::size_t first = 0; first < blocks; first += utils::delta::page_blocks)
            q.signatures_ += utils::delta::signatures(basis_.get(), size, first, options_.stop_);
        check(basisVersion(r) == r.delta_.basis_, "Download basis changed");
        return q;
    }

    auto DownloadSink::plan(const FileDeltaQuery& q, const FileDeltaReply& reply)
        -> utils::delta::DeltaPlan
    {
        auto& r = record_;
        auto& d = r.delta_;
        if (journal_ && (reply.version_ != r.version_ || reply.size_ != r.size_))
            throw FileChanged{};
        check(reply.version_.size() == 64 &&
                  reply.version_.find_first_not_of("0123456789abcdef") == std::string::npos,
              "Invalid delta version");
        auto result = downloadSlices(reply, q.basis_size_);
        if (journal_)
            check(d.digest_ == result.digest_ && d.fallback_ == result.ops_.empty(),
                  "Download plan changed");
        else
        {
            d.digest_ = result.digest_;
            d.fallback_ = result.ops_.empty();
            d.signatures_ = q.signatures_.size();
        }
        check(d.digest_.empty() || r.expected_.empty() || d.digest_ == r.expected_,
              "Unexpected remote digest");
        copied_ = d.reused_;
        begin(reply.size_, reply.version_);
        return result;
    }

    void DownloadSink::copy(std::uint64_t basis, std::uint64_t length)
    {
        check(basis_ != nullptr, "Missing download basis");
        utils::delta::seek(basis_.get(), basis);
        auto buffer = std::make_unique_for_overwrite<char[]>(chunk_bytes);
        while (length)
        {
            // Account only bytes belonging to this checkpoint, even after an unaligned literal.
            auto n = std::min<std::uint64_t>(
                {length, chunk_bytes, checkpoint_bytes - written_ % checkpoint_bytes});
            if (std::fread(buffer.get(), 1, n, basis_.get()) != n)
                ioFailure();
            copied_ += n;
            append(written_, {buffer.get(), n});
            length -= n;
        }
    }

    void DownloadSink::begin(std::uint64_t size, const std::string& version)
    {
        auto& r = record_;
        if (journal_)
        {
            if (size != r.size_ || version != r.version_)
                throw FileChanged{};
            state("DOWNLOADING");
            return;
        }
        check(size <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
              "File too large");
        const bool persist = options_.mode_ != client::ResumeMode::off && !version.empty();
        if (!persist && options_.mode_ == client::ResumeMode::required)
            throw std::runtime_error("Server does not support versioned downloads");
        r.version_ = version;
        r.size_ = size;
        r.state_ = "DOWNLOADING";
        r.prefix_ = hash_.digest();
        file_ = openFile(stage(r), Access::create);
        r.identity_ = inspect(file_).id_;
        if (persist)
        {
            auto db = std::make_unique<DownloadJournal>(options_.state_dir_, r.task_);
            db->insert(r);
            journal_ = std::move(db);
        }
    }
    void DownloadSink::checkpoint(bool final)
    {
        if (journal_ || !final)
            sync(file_);
        else if (std::fflush(file_.get()))
            ioFailure();
        auto next = record_;
        next.prefix_ = hash_.digest();
        next.confirmed_ = written_;
        if (next.delta_.enabled_)
        {
            next.delta_.reused_ = copied_;
            next.delta_.literal_ = written_ - copied_;
        }
        if (final)
        {
            next.digest_ = next.prefix_;
            next.state_ = options_.stop_.stop_requested() ? "READY" : "PUBLISHING";
        }
        if (journal_)
            journal_->save(next);
        record_ = std::move(next);
    }
    void DownloadSink::append(std::uint64_t offset, std::string_view block, std::size_t max_chunk)
    {
        const auto limit = max_chunk ? max_chunk : chunk_bytes;
        check(file_ && offset == written_ && !block.empty() && block.size() <= limit &&
                  written_ <= record_.size_ && block.size() <= record_.size_ - written_,
              "Invalid download chunk");
        while (!block.empty())
        {
            check(!options_.stop_.stop_requested(), "Download stopped");
            auto n =
                std::min<std::size_t>(block.size(), checkpoint_bytes - written_ % checkpoint_bytes);
            if (std::fwrite(block.data(), 1, n, file_.get()) != n)
                ioFailure();
            hash_.add(block.substr(0, n));
            written_ += n;
            block.remove_prefix(n);
            // Never checkpoint the final byte before a complete HTTP message or gRPC OK.
            if (journal_ && written_ % checkpoint_bytes == 0 && written_ < record_.size_)
                checkpoint(false);
        }
    }

    void DownloadSink::finish()
    {
        check(file_ && written_ == record_.size_, "Short download");
        if ((!record_.expected_.empty() && hash_.digest() != record_.expected_) ||
            (!record_.delta_.digest_.empty() && hash_.digest() != record_.delta_.digest_))
        {
            state("FAILED");
            throw std::runtime_error("SHA-256 mismatch");
        }
        checkpoint(true);
        publish();
    }

    void DownloadSink::publish()
    {
        basis_.reset();
        check(!options_.stop_.stop_requested(), "Download stopped");
        if (std::fclose(file_.release()))
            ioFailure();
        auto path = stage(record_);
        const auto dest = target(record_);
        if (record_.state_ != "PUBLISHING")
            state("PUBLISHING");
        {
            std::lock_guard lock(files::publicationMutex());
            const auto info = inspect(openFile(path, Access::inspect));
            check(info.id_ == record_.identity_ && info.size_ == record_.size_,
                  "Staging file changed");
            checkTarget(record_);
            if (record_.delta_.enabled_)
                check(basisVersion(record_) == record_.delta_.basis_, "Download basis changed");
            check(!options_.stop_.stop_requested(), "Download stopped");
            check(files::publishUpload(path, dest,
                                       record_.overwrite_ && (!record_.delta_.enabled_ ||
                                                              !record_.delta_.basis_.empty())),
                  "File already exists");
            if (!path.empty())
                fs::remove(path);
        }
        if (journal_)
            journal_->erase();
        else
            record_.task_.clear();
        record_.state_ = "DOWNLOADED";
    }
    void DownloadSink::pause(bool stale)
    {
        basis_.reset();
        file_.reset();
        if (journal_ && record_.state_ == "DOWNLOADING")
            state(stale ? "STALE" : "PAUSED");
    }
    void DownloadSink::abort(const fs::path& directory, const std::string& task)
    {
        DownloadJournal journal(directory, task);
        const auto record = journal.load();
        if (record.state_ != "PUBLISHING" || !recoverPublication(record, {}))
            removeStage(record);
        journal.erase();
    }
} // namespace netdisk::service::transfer
