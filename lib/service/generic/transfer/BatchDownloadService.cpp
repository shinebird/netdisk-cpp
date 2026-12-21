#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <array>
#include <chrono>
#include <utility>

#include <boost/scope/scope_exit.hpp>

#include <jwt-cpp/traits/boost-json/defaults.h>

#include <openssl/rand.h>

namespace netdisk::service::transfer
{
    namespace
    {
        auto nowMs() -> std::int64_t
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }
        auto identifier() -> std::string
        {
            std::array<unsigned char, 16> data{};
            if (RAND_bytes(data.data(), data.size()) != 1)
                throw std::runtime_error("Batch key generation failed");
            return hex({reinterpret_cast<const char*>(data.data()), data.size()});
        }
        auto digest(std::string_view key) -> std::string
        {
            utils::Sha256 hash;
            hash.add(key);
            return hash.digest();
        }
    } // namespace
    BatchDownloadService::BatchDownloadService(Active active, std::stop_token stop)
        : active_(std::move(active)), stop_(stop), cleanup_(stop,
                                                            [this]
                                                            {
                                                                const std::lock_guard lock(mutex_);
                                                                entries_.clear();
                                                            })
    {
    }

    void BatchDownloadService::prune(std::int64_t owner)
    {
        const auto now = nowMs();
        std::erase_if(entries_,
                      [&](const auto& pair)
                      {
                          const auto& e = pair.second;
                          return e.ready_ &&
                                 (e.info_.expires_ <= now ||
                                  (owner == e.owner_ && !active_(e.username_, e.digest_)));
                      });
    }

    auto BatchDownloadService::create(std::int64_t owner, const std::string& token,
                                      std::string_view path, boost::asio::random_access_file& file,
                                      const std::function<void()>& check) -> BatchExport
    {
        if (path.empty() || path.size() > 256U * 1024U)
            throw std::invalid_argument("Invalid directory");
        const auto jwt = ::jwt::decode(token);
        const auto expires = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 jwt.get_expires_at().time_since_epoch())
                                 .count();
        const auto id = identifier();
        Entry entry{};
        entry.owner_ = owner;
        entry.username_ = jwt.get_subject();
        entry.digest_ = digest(token);
        {
            const std::lock_guard lock(mutex_);
            prune(owner);
            std::size_t user{}, bytes{};
            for (const auto& [key, item] : entries_)
            {
                if (item.owner_ == owner)
                    ++user;
                bytes += item.ready_ ? item.manifest_.budget_ : batch_bytes;
            }
            if (stop_.stop_requested() || user >= 4 || entries_.size() >= 64 ||
                bytes + batch_bytes > 128U * 1024U * 1024U)
                throw BatchBusy();
            if (!entries_.try_emplace(id, entry).second)
                throw std::runtime_error("Duplicate batch id");
        }
        boost::scope::scope_exit rollback([&] { revoke(owner, id); });
        auto& manifest = entry.manifest_;
        manifest = buildBatch(localPath(path), &file, check);
        entry.info_ = {id,
                       pathText(manifest.root_),
                       expires,
                       static_cast<std::uint32_t>(manifest.files_.size()),
                       static_cast<std::uint32_t>(manifest.directories_.size()),
                       manifest.total_bytes_};
        BatchExport out{entry.info_, {}};
        out.items_.reserve(manifest.files_.size() + 1);
        auto append = [&](std::string_view name)
        {
            auto key = identifier();
            if (!entry.grants_.try_emplace(digest(key), out.items_.size()).second)
                throw std::runtime_error("Duplicate batch key");
            out.items_.push_back({std::string(name), std::move(key)});
        };
        for (const auto& item : manifest.files_)
        {
            check();
            append(item.alias_);
        }
        append(restore_name);
        entry.script_ = std::make_shared<const std::string>(batchRestoreScript(manifest));
        check();
        entry.ready_ = true;
        {
            const std::lock_guard lock(mutex_);
            auto found = entries_.find(id);
            if (found == entries_.end() || stop_.stop_requested())
                throw BatchBusy();
            if (expires <= nowMs() || !active_(entry.username_, entry.digest_))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
            found->second = std::move(entry);
        }
        rollback.set_active(false);
        return out;
    }

    auto BatchDownloadService::list(std::int64_t owner) -> std::vector<BatchInfo>
    {
        const std::lock_guard lock(mutex_);
        prune(owner);
        std::vector<BatchInfo> result;
        for (const auto& [id, e] : entries_)
            if (e.owner_ == owner && e.ready_)
                result.push_back(e.info_);
        return result;
    }

    void BatchDownloadService::revokeSession(std::int64_t owner, std::string_view digest)
    {
        const std::lock_guard lock(mutex_);
        // A still-building entry must pass the active-session check under this lock before
        // publication.
        std::erase_if(entries_,
                      [&](const auto& item)
                      {
                          const auto& entry = item.second;
                          return entry.ready_ && entry.owner_ == owner && entry.digest_ == digest;
                      });
    }

    auto BatchDownloadService::revoke(std::int64_t owner, std::string_view id) -> bool
    {
        const std::lock_guard lock(mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end() || it->second.owner_ != owner)
            return false;
        entries_.erase(it);
        return true;
    }

    auto BatchDownloadService::lookup(std::string_view name, std::string_view key)
        -> std::optional<BatchAccess>
    {
        if (key.size() != 32 || key.find_first_not_of("0123456789abcdef") != key.npos)
            return {};
        const auto hash = digest(key);
        const std::lock_guard lock(mutex_);
        if (stop_.stop_requested())
            return {};
        const auto now = nowMs();
        for (const auto& [id, e] : entries_)
        {
            if (!e.ready_ || e.info_.expires_ <= now)
                continue;
            const auto it = e.grants_.find(hash);
            if (it == e.grants_.end())
                continue;
            BatchAccess access{e.owner_, e.username_, e.digest_, {}, {}, std::string(name), {}};
            if (it->second == e.manifest_.files_.size())
            {
                if (name != restore_name)
                    return {};
                access.script_ = e.script_;
                access.version_ = e.info_.id_;
            }
            else
            {
                const auto& item = e.manifest_.files_[it->second];
                if (name != item.alias_)
                    return {};
                access.source_ = e.manifest_.root_ / localPath(item.relative_path_);
                access.version_ = item.snapshot_.version_;
            }
            return access;
        }
        return {};
    }
} // namespace netdisk::service::transfer
