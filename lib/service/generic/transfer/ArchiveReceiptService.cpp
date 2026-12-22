#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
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
    } // namespace

    auto receiptName(ReceiptState state) -> std::string_view
    {
        constexpr std::array names{"RECEIVING", "PUBLISHING", "COMMITTED", "PARTIAL", "FAILED"};
        return names.at(static_cast<unsigned>(state));
    }

    auto receiptError(ReceiptState state) -> std::string_view
    {
        if (state == ReceiptState::partial)
            return "PARTIAL_PUBLICATION";
        if (state == ReceiptState::failed)
            return "UPLOAD_FAILED";
        return {};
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
        if (count > 100)
            entries_.erase(personal);
        else if (total > 1000)
            entries_.erase(oldest);
    }

    ArchiveReceiptService::Claim::Claim(ArchiveReceiptService& service, std::int64_t owner,
                                        const std::string& id, std::string fingerprint)
        : service_(service), owner_(owner)
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
        std::lock_guard lock(service.mutex_);
        service.prune(owner);
        const Key key{owner, id};
        auto& entries = service.entries_;
        if (auto it = entries.find(key); it != entries.end())
        {
            if (it->second.fingerprint_ != fingerprint)
                throw UploadError(Issue::conflict, "Archive receipt parameters differ");
            throw UploadError(Issue::exists, "Archive receipt ID already used");
        }
        Entry item;
        item.status_.id_ = id;
        item.status_.created_ = nowMs();
        item.fingerprint_ = std::move(fingerprint);
        entry_ = &entries.emplace(key, std::move(item)).first->second;
    }
    ArchiveReceiptService::Claim::~Claim()
    {
        if (entry_)
            fail(0);
    }
    void ArchiveReceiptService::Claim::publishing(const ArchiveReceipt& receipt)
    {
        std::lock_guard lock(service_.mutex_);
        entry_->status_.receipt_ = receipt;
        entry_->status_.state_ = ReceiptState::publishing;
    }
    void ArchiveReceiptService::Claim::finish(ReceiptState state, std::uint64_t published) noexcept
    {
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
    void ArchiveReceiptService::Claim::commit() noexcept { finish(ReceiptState::committed, 0); }
    void ArchiveReceiptService::Claim::fail(std::uint64_t published) noexcept
    {
        finish(published ? ReceiptState::partial : ReceiptState::failed, published);
    }
    auto ArchiveReceiptService::get(std::int64_t owner, const std::string& id) -> ArchiveStatus
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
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
