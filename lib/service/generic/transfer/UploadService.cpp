#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/repository/sqlite/UploadRepository.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/scope/scope_exit.hpp>
#include <boost/uuid/random_generator.hpp>

#include <openssl/evp.h>

#ifdef _WIN32
    #include <io.h>
    #include <share.h>
    #include <windows.h>
#else
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace files = utils::filesystem;
    namespace
    {
        void require(bool ok, Issue issue = Issue::invalid,
                     const char* message = "Invalid upload request")
        {
            if (!ok)
                throw UploadError(issue, message);
        }

        auto now() -> std::int64_t
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }
        auto path(const std::string& bytes) -> fs::path
        {
            require(!bytes.contains('\0'));
            return fs::path(std::u8string(bytes.begin(), bytes.end()));
        }
        auto utf8(const fs::path& p) -> std::string
        {
            const auto value = p.u8string();
            return {value.begin(), value.end()};
        }

        auto stage(const UploadRecord& r) -> fs::path
        {
            require(r.id_.size() == 16);
            return path(r.directory_) / (".netdisk-upload-" + hex(r.id_) + ".part");
        }
        auto target(const UploadRecord& r) -> fs::path
        {
            return path(r.directory_) / path(r.name_);
        }

        struct Snapshot
        {
                std::string identity_, stamp_;
                std::uint64_t size_{};
                auto version() const -> std::string { return identity_ + ":" + stamp_; }
        };
        auto snapshot(const fs::path& p, bool unique = true) -> Snapshot
        {
#ifdef _WIN32
            auto handle =
                CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
            boost::scope::scope_exit close([&] { CloseHandle(handle); });
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle, &info))
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
            require(!(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT |
                                               FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_DIRECTORY)) &&
                        (!unique || info.nNumberOfLinks == 1),
                    Issue::conflict, "Unsafe file identity");
            const auto size =
                (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            return {std::format("{}:{}:{}:{}:{}", info.dwVolumeSerialNumber, info.nFileIndexHigh,
                                info.nFileIndexLow, info.ftCreationTime.dwHighDateTime,
                                info.ftCreationTime.dwLowDateTime),
                    std::format("{}:{}:{}", size, info.ftLastWriteTime.dwHighDateTime,
                                info.ftLastWriteTime.dwLowDateTime),
                    size};
#else
            struct stat info{};
            if (lstat(p.c_str(), &info) != 0)
                throw std::system_error(errno, std::generic_category());
            require(S_ISREG(info.st_mode) && (!unique || info.st_nlink == 1), Issue::conflict,
                    "Unsafe file identity");
            return {
                std::format("{}:{}", info.st_dev, info.st_ino),
                std::format("{}:{}:{}", info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec),
                static_cast<std::uint64_t>(info.st_size)};
#endif
        }

        auto original(const fs::path& p) -> std::string
        {
            require(!files::reservedUploadPath(p), Issue::denied, "Reserved file");
            return fs::exists(fs::symlink_status(p)) ? snapshot(p).version() : std::string{};
        }

        struct Hash
        {
                std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_{EVP_MD_CTX_new(),
                                                                             EVP_MD_CTX_free};
                static void verify(bool ok)
                {
                    if (!ok)
                        throw std::runtime_error("SHA-256 failed");
                }
                Hash()
                {
                    verify(ctx_ && EVP_DigestInit_ex(ctx_.get(), EVP_sha256(), nullptr) == 1);
                }
                void add(std::string_view bytes)
                {
                    verify(EVP_DigestUpdate(ctx_.get(), bytes.data(), bytes.size()) == 1);
                }
                auto digest() const -> std::string
                {
                    Hash copy;
                    verify(EVP_MD_CTX_copy_ex(copy.ctx_.get(), ctx_.get()) == 1);
                    std::string result(32, '\0');
                    verify(EVP_DigestFinal_ex(copy.ctx_.get(),
                                              reinterpret_cast<unsigned char*>(result.data()),
                                              nullptr) == 1);
                    return result;
                }
        };

        [[noreturn]] void ioError() { throw std::system_error(errno, std::generic_category()); }
        using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
        auto openFile(const fs::path& p, bool create = false) -> File
        {
#ifdef _WIN32
            auto* raw = _wfsopen(p.c_str(), create ? L"w+bx" : L"r+b", _SH_DENYWR);
#else
            auto* raw = std::fopen(p.c_str(), create ? "w+bx" : "r+b");
#endif
            if (!raw)
                ioError();
            return File(raw, std::fclose);
        }
        void sync(File& file)
        {
            if (std::fflush(file.get()) != 0)
                ioError();
#ifdef _WIN32
            if (_commit(_fileno(file.get())) != 0)
                ioError();
#else
            if (fsync(fileno(file.get())) != 0)
                ioError();
#endif
            if (std::fclose(file.release()) != 0)
                ioError();
        }
        auto rebuild(std::FILE* file, const UploadRecord& r,
                     const std::function<void(std::uint64_t)>& progress = {}) -> Hash
        {
            auto block = std::make_unique_for_overwrite<char[]>(chunk_bytes);
            Hash hash;
            for (auto left = r.offset_; left;)
            {
                if (progress)
                    progress(r.offset_ - left);
                auto n = std::min<std::uint64_t>(left, chunk_bytes);
                if (std::fread(block.get(), 1, n, file) != n)
                    ioError();
                hash.add({block.get(), n});
                left -= n;
            }
            require(hash.digest() == r.prefix_, Issue::digest, "Stored prefix changed");
            return hash;
        }

        void removeStage(const UploadRecord& r)
        {
            const auto p = stage(r);
            if (fs::exists(fs::symlink_status(p)))
            {
                require(snapshot(p).identity_ == r.identity_, Issue::conflict,
                        "Staging file changed");
                fs::remove(p);
            }
        }

        void complete(UploadRecord& r)
        {
            r.state_ = "COMMITTED";
            r.digest_ = r.prefix_;
            r.committed_ = now();
            r.expires_ = r.committed_ + receipt_seconds * 1000LL;
        }
    } // namespace

    auto hex(std::string_view raw) -> std::string
    {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string text;
        text.reserve(2 * raw.size());
        for (unsigned char b : raw)
        {
            text += digits[b >> 4];
            text += digits[b & 15];
        }
        return text;
    }
    auto binary(std::string_view text, std::size_t bytes) -> std::string
    {
        require(text.size() == 2 * bytes);
        auto value = [](char c) -> int
        {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            throw UploadError(Issue::invalid, "Invalid hex");
        };
        std::string result;
        for (std::size_t i = 0; i < text.size(); i += 2)
            result += static_cast<char>((value(text[i]) << 4) | value(text[i + 1]));
        return result;
    }

    struct Sessions
    {
            std::mutex mutex_;
            repository::sqlite::UploadRepository db_;
            std::unordered_set<std::string> active_;
            std::unordered_map<std::string, Hash> hashes_;
            bool readback_;
            Sessions(const fs::path& users, bool readback)
                : db_(files::uploadDatabasePath(),
                      utf8(users) + "|" + snapshot(users, false).identity_),
                  readback_(readback)
            {
            }

            auto find(std::int64_t owner, const std::string& id) -> UploadRecord
            {
                require(id.size() == 16);
                auto r = db_.find(owner, id);
                require(r.has_value(), Issue::missing, "No such upload");
                return std::move(*r);
            }
            std::unordered_map<std::string, std::uint64_t> verifying_;
            void status(UploadRecord& r) const
            {
                if (auto it = verifying_.find(r.id_); it != verifying_.end())
                {
                    r.state_ = "VERIFYING";
                    r.verified_ = it->second;
                }
                else if (active_.contains(r.id_))
                    r.state_ = "WRITING";
            }

            auto verify(std::FILE* file, const UploadRecord& r, const std::function<void()>& check)
                -> Hash
            {
                boost::scope::scope_exit clear(
                    [&]
                    {
                        std::lock_guard lock(mutex_);
                        verifying_.erase(r.id_);
                    });
                return rebuild(file, r,
                               [&](std::uint64_t n)
                               {
                                   check();
                                   std::lock_guard lock(mutex_);
                                   verifying_[r.id_] = n;
                               });
            }
            void available(const UploadRecord& r) const
            {
                require(!active_.contains(r.id_), Issue::busy, "Upload busy");
                require(r.state_ != "IN_DOUBT" && r.state_ != "PUBLISHING", Issue::uncertain,
                        "Publication uncertain");
                require(r.expires_ > now() && r.state_ != "EXPIRED", Issue::expired,
                        "Expired upload");
            }
            void recover(UploadRecord& r)
            {
                if (r.state_ == "WRITING" || r.state_ == "VERIFYING")
                    r.state_ = r.offset_ == r.size_ ? "READY" : "OPEN";
                else if (r.state_ == "PUBLISHING")
                {
                    r.state_ = "IN_DOUBT";
                    try
                    {
                        if (fs::exists(stage(r)))
                        {
                            if (snapshot(stage(r)).identity_ == r.identity_ &&
                                original(target(r)) == r.original_)
                                r.state_ = "READY";
                        }
                        else if (const auto s = snapshot(target(r));
                                 s.identity_ == r.identity_ && s.size_ == r.size_)
                        {
                            auto file = openFile(target(r));
                            rebuild(file.get(), r);
                            complete(r);
                        }
                    }
                    catch (...)
                    {
                        r.state_ = "IN_DOUBT";
                    }
                }
                else
                    return;
                db_.save(r);
            }
    };

    UploadService::UploadService(const std::string& users, bool readback, bool cross)
        : sessions_(std::make_unique<Sessions>(fs::canonical(path(users)), readback)), cross_(cross)
    {
        for (auto& r : sessions_->db_.pending(true, now()))
            sessions_->recover(r);
        cleanup();
    }
    UploadService::~UploadService() = default;

    void UploadService::cleanup()
    {
        auto& s = *sessions_;
        std::lock_guard lock(s.mutex_);
        const auto time = now();
        s.db_.purge(time);
        for (auto& r : s.db_.pending(false, time))
        {
            if (s.active_.contains(r.id_) || r.state_ == "PUBLISHING")
                continue;
            try
            {
                removeStage(r);
            }
            catch (...)
            {
                continue;
            }
            s.hashes_.erase(r.id_);
            r.state_ = "EXPIRED";
            r.expires_ = time + receipt_seconds * 1000LL;
            s.db_.save(r);
        }
    }
    auto UploadService::begin(std::int64_t owner, const Begin& b) -> UploadRecord
    {
        require(b.request_.size() == 16 && (b.expected_.empty() || b.expected_.size() == 32));
        require(b.directory_.size() <= 32768 && b.name_.size() <= 1024);
        const auto dir = path(b.directory_);
        const auto name = path(b.name_);
        require(dir.is_absolute() && files::validUploadFileName(name));
        cleanup();
        auto& s = *sessions_;
        std::lock_guard lock(s.mutex_);
        if (auto found = s.db_.find(owner, b.request_, true))
        {
            require(found->directory_ == b.directory_ && found->name_ == b.name_ &&
                        found->size_ == b.size_ && found->confirmed_ == b.confirmed_ &&
                        found->expected_ == b.expected_,
                    Issue::conflict, "Request ID reused with different metadata");
            s.status(*found);
            return *found;
        }
        require(s.db_.fits(owner, b.size_), Issue::limit, "Upload quota exceeded");
        fs::create_directories(dir);
        auto prior = original(dir / name);
        require(b.confirmed_ || prior.empty(), Issue::exists, "File already exists");
        UploadRecord r;
        const auto id = boost::uuids::random_generator()();
        r.id_.assign(reinterpret_cast<const char*>(id.data()), id.size());
        r.request_ = b.request_;
        r.directory_ = b.directory_;
        r.name_ = b.name_;
        r.expected_ = b.expected_;
        r.owner_ = owner;
        r.confirmed_ = b.confirmed_;
        r.size_ = b.size_;
        r.created_ = now();
        r.expires_ = r.created_ + session_seconds * 1000LL;
        r.original_ = std::move(prior);
        r.prefix_ = Hash().digest();
        r.state_ = r.size_ ? "OPEN" : "READY";
        auto p = stage(r);
        auto file = openFile(p, true);
        boost::scope::scope_exit rollback(
            [&]
            {
                file.reset();
                std::error_code ec;
                fs::remove(p, ec);
            });
        sync(file);
        const auto info = snapshot(p);
        r.identity_ = info.identity_;
        r.stamp_ = info.stamp_;
        s.db_.insert(r);
        rollback.set_active(false);
        return r;
    }
    auto UploadService::get(std::int64_t owner, const std::string& id) -> UploadRecord
    {
        std::lock_guard lock(sessions_->mutex_);
        auto record = sessions_->find(owner, id);
        sessions_->status(record);
        return record;
    }
    auto UploadService::list(std::int64_t owner, const std::string& state, const std::string& after,
                             unsigned limit) -> UploadPage
    {
        require(limit <= 128 && (after.empty() || after.size() == 16) && state.size() <= 32);
        std::lock_guard lock(sessions_->mutex_);
        if (!after.empty())
            sessions_->find(owner, after);
        limit = limit ? limit : 32;
        // At most eight unfinished uploads per user. Apply transient worker states
        // before pagination, without a SQLite write on every network read.
        const bool live =
            state == "OPEN" || state == "READY" || state == "WRITING" || state == "VERIFYING";
        require(state.empty() || live || state == "COMMITTED" || state == "EXPIRED" ||
                state == "ABORTED" || state == "PUBLISHING" || state == "IN_DOUBT");
        auto page = sessions_->db_.page(owner, live ? "ACTIVE" : state, after, live ? 128 : limit);
        for (auto& item : page.items_)
            sessions_->status(item);
        if (live)
        {
            std::erase_if(page.items_, [&](const auto& r) { return r.state_ != state; });
            if (page.items_.size() > limit)
            {
                page.items_.resize(limit);
                page.next_ = page.items_.back().id_;
            }
        }
        return page;
    }

    struct UploadWriter::State
    {
            Sessions& sessions_;
            UploadRecord record_;
            File file_{nullptr, std::fclose};
            Hash prefix_, part_;
            std::uint64_t pending_{};
            bool confirmed_{};
            State(Sessions& sessions, UploadRecord r) : sessions_(sessions), record_(std::move(r))
            {
            }
            void attach(const std::function<void()>& check)
            {
                auto& r = record_;
                const auto p = stage(r);
                auto info = snapshot(p);
                require(info.identity_ == r.identity_ && info.size_ >= r.offset_, Issue::conflict,
                        "Staging file changed");
                if (info.size_ > r.offset_)
                    fs::resize_file(p, r.offset_);
                file_ = openFile(p);
                bool cached = false;
                {
                    std::lock_guard lock(sessions_.mutex_);
                    auto node = sessions_.hashes_.extract(r.id_);
                    if (!node.empty() && info.stamp_ == r.stamp_)
                    {
                        prefix_ = std::move(node.mapped());
                        cached = true;
                    }
                }
                if (!cached)
                    prefix_ = sessions_.verify(file_.get(), r, check);
#ifdef _WIN32
                if (_fseeki64(file_.get(), static_cast<std::int64_t>(r.offset_), SEEK_SET))
                    ioError();
#else
                if (fseeko(file_.get(), static_cast<off_t>(r.offset_), SEEK_SET))
                    ioError();
#endif
            }
            ~State()
            {
                file_.reset();
                std::lock_guard lock(sessions_.mutex_);
                sessions_.active_.erase(record_.id_);
            }
    };
    UploadWriter::UploadWriter(std::unique_ptr<State> state) : state_(std::move(state)) {}
    UploadWriter::~UploadWriter() = default;

    auto UploadService::open(std::int64_t owner, const std::string& id, std::uint64_t offset)
        -> std::unique_ptr<UploadWriter>
    {
        auto& s = *sessions_;
        std::unique_lock lock(s.mutex_);
        auto r = s.find(owner, id);
        s.available(r);
        require(r.state_ == "OPEN" && offset == r.offset_, Issue::conflict,
                "Check committedOffset");
        // The in-memory lease fences writers. Advance the durable generation at checkpoint.
        s.active_.insert(id);
        lock.unlock();
        try
        {
            auto state = std::make_unique<UploadWriter::State>(s, std::move(r));
            return std::unique_ptr<UploadWriter>(new UploadWriter(std::move(state)));
        }
        catch (...)
        {
            std::lock_guard guard(s.mutex_);
            s.active_.erase(id);
            throw;
        }
    }

    void UploadWriter::append(std::uint64_t offset, std::string_view bytes,
                              const std::function<void()>& check)
    {
        auto& w = *state_;
        auto& r = w.record_;
        require(!bytes.empty() && bytes.size() <= chunk_bytes && offset == r.offset_ + w.pending_ &&
                bytes.size() <= r.size_ - offset && bytes.size() <= checkpoint_bytes - w.pending_);
        if (!w.file_)
            w.attach(check);
        if (std::fwrite(bytes.data(), 1, bytes.size(), w.file_.get()) != bytes.size())
            ioError();
        w.part_.add(bytes);
        w.prefix_.add(bytes);
        w.pending_ += bytes.size();
    }
    void UploadWriter::checkpoint(std::uint64_t offset, std::uint64_t length,
                                  std::string_view digest)
    {
        auto& w = *state_;
        auto& r = w.record_;
        require(length && offset == r.offset_ && length == w.pending_ && digest.size() == 32);
        require(w.part_.digest() == digest, Issue::digest, "Part digest mismatch");
        sync(w.file_);
        const auto info = snapshot(stage(r));
        require(info.identity_ == r.identity_ && info.size_ == offset + length, Issue::conflict,
                "Staging file changed");
        r.prefix_ = w.prefix_.digest();
        r.offset_ += length;
        r.stamp_ = info.stamp_;
        r.expires_ = now() + session_seconds * 1000LL;
        if (r.offset_ == r.size_)
            r.state_ = "READY";
        w.part_ = Hash();
        w.pending_ = 0;
        std::lock_guard lock(w.sessions_.mutex_);
        ++r.generation_;
        w.sessions_.db_.save(r);
        w.confirmed_ = true;
        w.sessions_.hashes_.insert_or_assign(r.id_, std::move(w.prefix_));
    }
    auto UploadWriter::finish() const -> UploadRecord
    {
        require(state_->confirmed_ && !state_->pending_);
        return state_->record_;
    }

    auto UploadService::commit(std::int64_t owner, const std::string& id, const std::string& digest,
                               const std::function<void()>& check) -> UploadRecord
    {
        auto& s = *sessions_;
        std::unique_lock lock(s.mutex_);
        auto r = s.find(owner, id);
        s.available(r);
        const auto& expected = digest.empty() ? r.expected_ : digest;
        require(expected.size() == 32);
        require(r.expected_.empty() || expected == r.expected_, Issue::conflict,
                "Expected digest changed");
        if (r.state_ == "COMMITTED")
        {
            require(r.digest_ == expected, Issue::conflict, "Receipt digest mismatch");
            return r;
        }
        require(r.state_ == "READY", Issue::conflict, "Upload incomplete");
        require(expected == r.prefix_, Issue::digest, "File digest mismatch");
        s.active_.insert(id);
        boost::scope::scope_exit release(
            [&]
            {
                if (!lock.owns_lock())
                    lock.lock();
                s.active_.erase(id);
            });
        const bool verify = s.readback_ || !s.hashes_.contains(id);
        lock.unlock();
        auto p = stage(r);
        const auto dest = target(r);
        auto info = snapshot(p);
        require(info.identity_ == r.identity_ && info.size_ == r.size_, Issue::conflict,
                "Staging file changed");
        if (verify || info.stamp_ != r.stamp_)
        {
            auto file = openFile(p);
            s.verify(file.get(), r, check);
        }
        std::lock_guard publish(files::publicationMutex());
        require(snapshot(p).version() == info.version() && original(dest) == r.original_,
                Issue::conflict, "Target or staging file changed");
        check();
        lock.lock();
        r.state_ = "PUBLISHING";
        s.db_.save(r);
        try
        {
            check();
            require(files::publishUpload(p, dest, !r.original_.empty()), Issue::exists,
                    "Target exists");
        }
        catch (...)
        {
            r.state_ = "READY";
            s.db_.save(r);
            throw;
        }
        if (!p.empty())
            fs::remove(p);
        complete(r);
        s.db_.save(r);
        s.hashes_.erase(id);
        return r;
    }
    auto UploadService::abort(std::int64_t owner, const std::string& id) -> UploadRecord
    {
        auto& s = *sessions_;
        std::lock_guard lock(s.mutex_);
        auto r = s.find(owner, id);
        s.available(r);
        if (r.state_ == "ABORTED")
            return r;
        require(r.state_ != "COMMITTED", Issue::conflict, "Upload already committed");
        removeStage(r);
        s.hashes_.erase(id);
        r.state_ = "ABORTED";
        r.expires_ = now() + receipt_seconds * 1000LL;
        s.db_.save(r);
        return r;
    }
} // namespace netdisk::service::transfer
