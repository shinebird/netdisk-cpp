#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <array>

namespace netdisk::service::transfer
{
    namespace
    {
        auto nowMs() -> std::int64_t
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }
        constexpr std::int64_t retention_ms = archive_retention_seconds * 1000LL;
        [[noreturn]] void duplicate(bool same)
        {
            if (!same)
                throw UploadError(Issue::conflict, "Archive receipt parameters differ");
            throw UploadError(Issue::exists, "Archive receipt ID already used");
        }
    } // namespace

    auto receiptName(ReceiptState state) -> std::string_view
    {
        constexpr std::array names{"RECEIVING", "PUBLISHING", "COMMITTED",
                                   "PARTIAL",   "FAILED",     "IN_DOUBT"};
        return names.at(static_cast<unsigned>(state));
    }

    auto receiptError(ReceiptState state) -> std::string_view
    {
        if (state == ReceiptState::partial)
            return "PARTIAL_PUBLICATION";
        if (state == ReceiptState::in_doubt)
            return "PUBLICATION_UNCERTAIN";
        if (state == ReceiptState::failed)
            return "UPLOAD_FAILED";
        return {};
    }

    void ArchiveReceiptService::initialize(repository::ArchiveReceiptStore store)
    {
        auto now = nowMs();
        store->recover(now, now + retention_ms);
        store_ = std::move(store);
    }

    void ArchiveReceiptService::cleanup()
    {
        if (store_)
            store_->purge(nowMs());
    }

    // Called with the mutex held. An active entry is pinned by its sole claim.
    void ArchiveReceiptService::prune(std::int64_t owner)
    {
        const auto cutoff = Clock::now() - std::chrono::seconds(archive_retention_seconds);
        auto oldest = entries_.end(), personal = entries_.end();
        std::size_t total{}, count{};
        for (auto it = entries_.begin(); it != entries_.end();)
        {
            if (!it->second.status_.finished_)
            {
                ++it;
                continue;
            }
            if (it->second.ended_ <= cutoff)
            {
                it = entries_.erase(it);
                continue;
            }
            ++total;
            if (oldest == entries_.end() || it->second.ended_ < oldest->second.ended_)
                oldest = it;
            if (it->first.first == owner)
            {
                ++count;
                if (personal == entries_.end() || it->second.ended_ < personal->second.ended_)
                    personal = it;
            }
            ++it;
        }
        if (count > repository::archive_owner_limit)
            entries_.erase(personal);
        else if (total > repository::archive_total_limit)
            entries_.erase(oldest);
    }

    ArchiveReceiptService::Claim::Claim(ArchiveReceiptService& service, std::int64_t owner,
                                        const std::string& id, std::string fingerprint)
        : service_(service), owner_(owner)
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
        if (service.store_)
        {
            auto& r = record_.emplace();
            r.owner_ = owner;
            r.id_ = id;
            r.fingerprint_ = std::move(fingerprint);
            return;
        }
        std::lock_guard lock(service.mutex_);
        service.prune(owner);
        const Key key{owner, id};
        auto& entries = service.entries_;
        if (auto it = entries.find(key); it != entries.end())
            duplicate(it->second.fingerprint_ == fingerprint);
        Entry item;
        item.status_.id_ = id;
        item.status_.created_ = nowMs();
        item.fingerprint_ = std::move(fingerprint);
        entry_ = &entries.emplace(key, std::move(item)).first->second;
    }
    ArchiveReceiptService::Claim::~Claim()
    {
        // Only the in-memory claim can be finalized on the network thread.
        if (entry_)
            finish(ReceiptState::failed, 0);
    }
    void ArchiveReceiptService::Claim::beginReceiving()
    {
        if (!record_)
            return;
        auto& r = *record_;
        r.created_ = nowMs();
        if (auto prior = service_.store_->insert(r))
            duplicate(*prior == r.fingerprint_);
        r.state_ = "RECEIVING";
    }

    void ArchiveReceiptService::Claim::failReceiving() noexcept
    {
        if (!record_ || record_->state_ != "RECEIVING")
            return;
        try
        {
            fail(0);
        }
        catch (...)
        { /* An interrupted registration is recovered on restart. */
        }
    }

    void ArchiveReceiptService::Claim::publishing(const ArchiveReceipt& receipt)
    {
        if (record_)
        {
            auto next = *record_;
            next.state_ = "PUBLISHING";
            next.digest_ = receipt.digest_;
            next.size_ = receipt.archive_size_;
            next.extracted_ = receipt.extracted_size_;
            next.files_ = receipt.files_;
            next.directories_ = receipt.directories_;
            service_.store_->save(next, record_->state_);
            *record_ = std::move(next);
            return;
        }
        std::lock_guard lock(service_.mutex_);
        entry_->status_.receipt_ = receipt;
        entry_->status_.state_ = ReceiptState::publishing;
    }
    void ArchiveReceiptService::Claim::finish(ReceiptState state, std::uint64_t published)
    {
        if (record_)
        {
            auto r = std::move(*record_);
            record_.reset();
            const auto previous = std::move(r.state_);
            r.finished_ = nowMs();
            r.expires_ = r.finished_ + retention_ms;
            r.state_ = receiptName(state);
            r.error_ = receiptError(state);
            r.published_ = published;
            if (state != ReceiptState::committed)
                r.digest_.clear();
            try
            {
                service_.store_->save(r, previous);
            }
            catch (...)
            {
                // Publication is irreversible. Never replace a committed result with a
                // failure, even if SQLite could not confirm the final transaction.
                if (previous == "PUBLISHING")
                {
                    r.state_ = "IN_DOUBT";
                    r.error_ = receiptError(ReceiptState::in_doubt);
                    r.published_ = 0;
                    r.digest_.clear();
                    service_.store_->save(r, previous);
                }
                throw;
            }
            return;
        }
        std::lock_guard lock(service_.mutex_);
        auto& status = entry_->status_;
        status.state_ = state;
        if (state != ReceiptState::committed)
            status.receipt_.reset();
        status.published_ = published;
        status.finished_ = nowMs();
        entry_->ended_ = Clock::now();
        entry_ = nullptr;
        service_.prune(owner_);
    }
    void ArchiveReceiptService::Claim::commit() { finish(ReceiptState::committed, 0); }
    void ArchiveReceiptService::Claim::fail(std::uint64_t published)
    {
        finish(published ? ReceiptState::partial : ReceiptState::failed, published);
    }
    auto ArchiveReceiptService::query(core::work::WorkManager& workers, std::int64_t owner,
                                      std::string id, std::stop_token stop)
        -> boost::cobalt::task<ArchiveStatus>
    {
        if (!persistent())
            co_return get(owner, id);
        auto read = [&] { return get(owner, id); };
        co_return co_await core::work::run(workers, core::work::WorkKind::file, read, stop);
    }

    auto ArchiveReceiptService::get(std::int64_t owner, const std::string& id) -> ArchiveStatus
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
        if (store_)
        {
            auto row = store_->find(owner, id, nowMs());
            if (!row)
                throw UploadError(Issue::missing, "Archive receipt not found");
            ArchiveStatus status;
            status.id_ = id;
            status.created_ = row->created_;
            status.finished_ = row->finished_;
            status.published_ = row->published_;
            using enum ReceiptState;
            for (auto state : {receiving, publishing, committed, partial, failed, in_doubt})
            {
                if (row->state_ != receiptName(state))
                    continue;
                if (row->error_ != receiptError(state))
                    throw std::runtime_error("Invalid archive receipt error");
                status.state_ = state;
                if (state == committed)
                    status.receipt_ = ArchiveReceipt{row->size_, row->extracted_, row->files_,
                                                     row->directories_, row->digest_};
                return status;
            }
            throw std::runtime_error("Unknown stored archive receipt state");
        }
        std::lock_guard lock(mutex_);
        prune(owner);
        auto it = entries_.find({owner, id});
        if (it == entries_.end())
            throw UploadError(Issue::missing, "Archive receipt not found");
        auto status = it->second.status_;
        if (status.state_ != ReceiptState::committed)
            status.receipt_.reset();
        return status;
    }
} // namespace netdisk::service::transfer
