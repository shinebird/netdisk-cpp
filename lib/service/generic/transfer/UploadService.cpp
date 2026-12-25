#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferEstimate.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <boost/scope/scope_exit.hpp>
#include <boost/uuid/random_generator.hpp>

#ifdef _WIN32
    #include <io.h>
    #include <share.h>
#else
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
        auto stage(const UploadRecord& r) -> fs::path
        {
            require(r.id_.size() == 16);
            return path(r.directory_) / (".netdisk-upload-" + hex(r.id_) + ".part");
        }
        auto target(const UploadRecord& r) -> fs::path
        {
            return path(r.directory_) / path(r.name_);
        }

        auto snapshot(const fs::path& p) -> files::UploadSnapshot
        {
            auto result = files::uploadSnapshot(p, true);
            require(result.has_value(), Issue::conflict, "Unsafe file identity");
            return std::move(*result);
        }

        auto original(const fs::path& p) -> std::string
        {
            require(!files::reservedUploadPath(p), Issue::denied, "Reserved file");
            return fs::exists(fs::symlink_status(p)) ? snapshot(p).version() : std::string{};
        }

        auto eligible(std::uint64_t size) -> bool
        {
            return size >= utils::delta::min_size && size <= utils::delta::max_size;
        }
        auto basisFile(const UploadRecord& r, std::uint64_t& size)
        {
            const auto p = target(r);
            auto info = snapshot(p);
            require(!r.original_.empty() && info.version() == r.original_ && eligible(info.size_),
                    Issue::conflict, "Upload basis changed");
            size = info.size_;
            auto file = utils::compression::openContent(
                p, utils::compression::contentVersion(p, size), size);
            require(original(p) == r.original_, Issue::conflict, "Upload basis changed");
            return file;
        }
        using Hash = utils::Sha256;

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

    struct Sessions
    {
            std::mutex mutex_;
            struct Inspection
            {
                    UploadRecord file_;
                    std::chrono::steady_clock::time_point expires_;
                    unsigned next_{};
                    bool busy_{};
            };
            std::unordered_map<std::string, Inspection> probes_;
            repository::UploadStore store_;
            std::unordered_set<std::string> active_;
            std::unordered_map<std::string, Hash> hashes_;
            bool readback_;
            Sessions(repository::UploadStore store, bool readback)
                : store_(std::move(store)), readback_(readback)
            {
            }

            auto find(std::int64_t owner, const std::string& id) -> UploadRecord
            {
                require(id.size() == 16);
                auto r = store_->find(owner, id);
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
                store_->save(r);
            }
    };

    UploadService::UploadService(repository::UploadStore store, bool readback, bool cross)
        : sessions_(std::make_unique<Sessions>(std::move(store), readback)), cross_(cross)
    {
        for (auto& r : sessions_->store_->pending(true, now()))
            sessions_->recover(r);
        cleanup();
    }
    UploadService::~UploadService() = default;

    void UploadService::cleanup()
    {
        auto& s = *sessions_;
        std::lock_guard lock(s.mutex_);
        const auto time = now();
        s.store_->purge(time);
        for (auto& r : s.store_->pending(false, time))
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
            s.store_->save(r);
        }
    }
    auto UploadService::inspect(std::int64_t owner, const FileProbe& in, std::stop_token stop)
        -> FileProbeReply
    {
        using Clock = std::chrono::steady_clock;
        constexpr auto lease = std::chrono::seconds(120);
        auto& s = *sessions_;
        FileProbeReply out;
        if (in.action_ == "open")
        {
            require(in.directory_.size() <= 32768 && in.name_.size() <= 1024 &&
                    path(in.directory_).is_absolute() &&
                    files::validUploadFileName(path(in.name_)));
            out.available_ = inspectSpace(path(in.directory_));
            UploadRecord file;
            file.directory_ = in.directory_;
            file.name_ = in.name_;
            file.owner_ = owner;
            file.size_ = in.size_;
            file.original_ = original(target(file));
            out.exists_ = !file.original_.empty();
            if (out.exists_ && !in.confirmed_)
            {
                out.issue_ = "DESTINATION_EXISTS";
                return out;
            }
            if (!s.store_->fits(owner, in.size_, repository::UploadLimits{}))
            {
                out.issue_ = "UPLOAD_QUOTA_EXCEEDED";
                return out;
            }
            if (out.exists_)
                out.basis_ = snapshot(target(file)).size_;
            const auto id = boost::uuids::random_generator()();
            out.id_.assign(reinterpret_cast<const char*>(id.data()), id.size());
            std::lock_guard lock(s.mutex_);
            std::erase_if(s.probes_, [](const auto& item)
                          { return !item.second.busy_ && item.second.expires_ <= Clock::now(); });
            require(s.probes_.size() < 8 &&
                        std::none_of(s.probes_.begin(), s.probes_.end(),
                                     [&](const auto& x) { return x.second.file_.owner_ == owner; }),
                    Issue::busy, "Preflight busy");
            require(
                s.probes_
                    .emplace(out.id_, Sessions::Inspection{std::move(file), Clock::now() + lease})
                    .second);
            return out;
        }
        require(in.id_.size() == 16);
        UploadRecord file;
        {
            std::lock_guard lock(s.mutex_);
            auto it = s.probes_.find(in.id_);
            require(it != s.probes_.end() && it->second.file_.owner_ == owner, Issue::missing,
                    "No preflight");
            auto& probe = it->second;
            out.id_ = in.id_;
            if (in.action_ == "cancel")
            {
                s.probes_.erase(it);
                return out;
            }
            require(!probe.busy_ && probe.expires_ > Clock::now(), Issue::expired,
                    "Preflight expired");
            if (in.action_ == "status")
            {
                probe.expires_ = Clock::now() + lease;
                return out;
            }
            require(in.action_ == "finish" || (in.action_ == "page" && in.first_ == probe.next_ &&
                                               eligible(probe.file_.size_)));
            file = probe.file_;
            probe.busy_ = true;
        }
        bool keep = false;
        boost::scope::scope_exit release(
            [&]
            {
                std::lock_guard lock(s.mutex_);
                auto it = s.probes_.find(in.id_);
                if (it == s.probes_.end())
                    return;
                if (!keep)
                {
                    s.probes_.erase(it);
                    return;
                }
                it->second.busy_ = false;
                it->second.next_ += utils::delta::page_blocks;
                it->second.expires_ = Clock::now() + lease;
            });
        if (in.action_ == "page")
        {
            auto input = basisFile(file, out.basis_);
            require(in.first_ <= (out.basis_ - 1) / utils::delta::blockSize(out.basis_));
            out.signatures_ = utils::delta::signatures(input.get(), out.basis_, in.first_, stop);
        }
        require(original(target(file)) == file.original_, Issue::conflict, "Upload basis changed");
        keep = in.action_ == "page";
        return out;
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
        if (auto found = s.store_->findByRequest(owner, b.request_))
        {
            require(found->directory_ == b.directory_ && found->name_ == b.name_ &&
                        found->size_ == b.size_ && found->confirmed_ == b.confirmed_ &&
                        found->expected_ == b.expected_ && found->delta_.enabled_ == b.delta_,
                    Issue::conflict, "Request ID reused with different metadata");
            s.status(*found);
            return *found;
        }
        require(s.store_->fits(owner, b.size_, repository::UploadLimits{}), Issue::limit,
                "Upload quota exceeded");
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
        r.delta_.enabled_ = b.delta_;
        if (b.delta_)
            r.delta_.fallback_ =
                r.original_.empty() || !eligible(r.size_) || !eligible(snapshot(dir / name).size_);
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
        s.store_->insert(r);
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
        auto page =
            sessions_->store_->page(owner, live ? "ACTIVE" : state, after, live ? 128 : limit);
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

    auto UploadService::signatures(std::int64_t owner, const std::string& id, unsigned first,
                                   std::stop_token stop) -> SignaturePage
    {
        auto r = get(owner, id);
        require(r.delta_.enabled_ && r.state_ == "OPEN" && first % utils::delta::page_blocks == 0);
        if (r.delta_.fallback_)
        {
            require(!first);
            return {};
        }
        SignaturePage result;
        auto file = basisFile(r, result.size_);
        require(first <= (result.size_ - 1) / utils::delta::blockSize(result.size_));
        result.bytes_ = utils::delta::signatures(file.get(), result.size_, first, stop);
        require(original(target(r)) == r.original_, Issue::conflict, "Upload basis changed");
        return result;
    }

    struct UploadWriter::State
    {
            Sessions& sessions_;
            UploadRecord record_;
            File file_{nullptr, std::fclose};
            File basis_{nullptr, std::fclose};
            std::uint64_t basis_size_{}, copied_{};
            Hash prefix_, part_;
            std::uint64_t pending_{};
            bool confirmed_{};
            bool prefix_digest_{};
            State(Sessions& sessions, UploadRecord r, bool prefix_digest)
                : sessions_(sessions), record_(std::move(r)), prefix_digest_(prefix_digest)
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

    auto UploadService::open(std::int64_t owner, const std::string& id, std::uint64_t offset,
                             bool delta, std::string_view digest, bool fallback, bool prefix_digest)
        -> std::unique_ptr<UploadWriter>
    {
        auto& s = *sessions_;
        std::unique_lock lock(s.mutex_);
        auto r = s.find(owner, id);
        s.available(r);
        require(r.state_ == "OPEN" && offset == r.offset_, Issue::conflict,
                "Check committedOffset");
        require(r.delta_.enabled_ == delta && (delta || (digest.empty() && !fallback)));
        if (delta)
        {
            require(fallback ? digest.empty() : digest.size() == 32);
            if (r.offset_ || r.delta_.fallback_)
                require(fallback == r.delta_.fallback_ && digest == r.delta_.digest_,
                        Issue::conflict, "Changed delta plan");
            r.delta_.digest_ = digest;
            r.delta_.fallback_ = fallback;
        }
        // The in-memory lease fences writers. Advance the durable generation at checkpoint.
        s.active_.insert(id);
        lock.unlock();
        try
        {
            if (delta && original(target(r)) != r.original_)
                throw UploadError(Issue::conflict, "Upload basis changed");
            if (delta && !offset && !r.original_.empty() && eligible(r.size_))
            {
                auto size = snapshot(target(r)).size_;
                if (eligible(size))
                    r.delta_.signatures_ = ((size - 1) / utils::delta::blockSize(size) + 1) *
                                           utils::delta::signature_bytes;
            }
            auto state = std::make_unique<UploadWriter::State>(s, std::move(r), prefix_digest);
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
                              const std::function<void()>& check, std::size_t max_chunk)
    {
        auto& w = *state_;
        auto& r = w.record_;
        require(!bytes.empty() && bytes.size() <= max_chunk && offset == r.offset_ + w.pending_ &&
                bytes.size() <= r.size_ - offset && bytes.size() <= checkpoint_bytes - w.pending_);
        if (!w.file_)
            w.attach(check);
        if (std::fwrite(bytes.data(), 1, bytes.size(), w.file_.get()) != bytes.size())
            ioError();
        // The first part and the verified prefix cover exactly the same bytes.
        // When prefix_digest_ is negotiated, only the cumulative prefix SHA-256 is computed.
        if (r.offset_ != 0 && !w.prefix_digest_)
            w.part_.add(bytes);
        w.prefix_.add(bytes);
        w.pending_ += bytes.size();
    }
    void UploadWriter::copy(std::uint64_t output, std::uint64_t basis, std::uint64_t length,
                            const std::function<void()>& check)
    {
        auto& w = *state_;
        auto& r = w.record_;
        require(r.delta_.enabled_ && !r.delta_.fallback_ && length &&
                output == r.offset_ + w.pending_ && length <= checkpoint_bytes - w.pending_ &&
                length <= r.size_ - output);
        if (!w.basis_)
            w.basis_ = basisFile(r, w.basis_size_);
        require(basis < w.basis_size_ && length <= w.basis_size_ - basis);
        utils::delta::seek(w.basis_.get(), basis);
        auto buffer = std::make_unique_for_overwrite<char[]>(chunk_bytes);
        while (length)
        {
            check();
            auto n = std::min<std::uint64_t>(length, chunk_bytes);
            if (std::fread(buffer.get(), 1, n, w.basis_.get()) != n)
                ioError();
            append(output, {buffer.get(), n}, check);
            w.copied_ += n;
            output += n;
            length -= n;
        }
    }

    void UploadWriter::checkpoint(std::uint64_t offset, std::uint64_t length,
                                  std::string_view digest, bool prefix_digest)
    {
        auto& w = *state_;
        auto& r = w.record_;
        require(prefix_digest == w.prefix_digest_, Issue::invalid, "Mismatched digest mode");
        require(length && offset == r.offset_ && length == w.pending_ && digest.size() == 32);
        const auto prefix = w.prefix_.digest();
        require((prefix_digest || offset == 0 ? prefix : w.part_.digest()) == digest, Issue::digest,
                "Part digest mismatch");
        if (r.delta_.enabled_)
        {
            require(original(target(r)) == r.original_, Issue::conflict, "Upload basis changed");
            r.delta_.reused_ += w.copied_;
            r.delta_.literal_ += length - w.copied_;
            w.copied_ = 0;
            if (offset + length == r.size_ && !r.delta_.fallback_)
                require(r.delta_.digest_ == prefix, Issue::digest, "Delta source digest mismatch");
        }
        sync(w.file_);
        const auto info = snapshot(stage(r));
        require(info.identity_ == r.identity_ && info.size_ == offset + length, Issue::conflict,
                "Staging file changed");
        r.prefix_ = prefix;
        r.offset_ += length;
        r.stamp_ = info.stamp_;
        r.expires_ = now() + session_seconds * 1000LL;
        if (r.offset_ == r.size_)
            r.state_ = "READY";
        w.part_ = Hash();
        w.pending_ = 0;
        std::lock_guard lock(w.sessions_.mutex_);
        ++r.generation_;
        w.sessions_.store_->save(r);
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
        s.store_->save(r);
        try
        {
            check();
            require(files::publishUpload(p, dest, !r.original_.empty()), Issue::exists,
                    "Target exists");
        }
        catch (...)
        {
            r.state_ = "READY";
            s.store_->save(r);
            throw;
        }
        if (!p.empty())
            fs::remove(p);
        complete(r);
        s.store_->save(r);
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
        s.store_->save(r);
        return r;
    }
} // namespace netdisk::service::transfer
