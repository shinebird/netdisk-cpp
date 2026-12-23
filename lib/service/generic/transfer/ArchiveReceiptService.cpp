#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <array>
#include <chrono>
#include <utility>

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

    void ArchiveReceiptService::cleanup() { store_->purge(nowMs()); }

    ArchiveReceiptService::Claim::Claim(ArchiveReceiptService& service, std::int64_t owner,
                                        const std::string& id, std::string fingerprint)
        : service_(service)
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
        record_.owner_ = owner;
        record_.id_ = id;
        record_.fingerprint_ = std::move(fingerprint);
        // Reserve in-memory IDs even while the request is waiting for a work permit.
        if (service_.store_->capabilities().inline_access_)
            beginReceiving();
    }
    ArchiveReceiptService::Claim::~Claim()
    {
        if (registered_ && service_.store_->capabilities().inline_access_)
            failReceiving();
    }
    void ArchiveReceiptService::Claim::beginReceiving()
    {
        if (registered_)
            return;
        record_.created_ = nowMs();
        record_.state_ = "RECEIVING";
        if (auto prior = service_.store_->insert(record_))
            duplicate(*prior == record_.fingerprint_);
        registered_ = true;
    }
    void ArchiveReceiptService::Claim::failReceiving(std::string_view error) noexcept
    {
        if (!registered_ || record_.state_ != "RECEIVING")
            return;
        try
        {
            fail(0, error);
        }
        catch (...)
        { /* An interrupted registration is recovered on restart. */
        }
    }

    void ArchiveReceiptService::Claim::publishing(const ArchiveReceipt& receipt)
    {
        auto next = record_;
        next.state_ = "PUBLISHING";
        next.digest_ = receipt.digest_;
        next.size_ = receipt.archive_size_;
        next.extracted_ = receipt.extracted_size_;
        next.files_ = receipt.files_;
        next.directories_ = receipt.directories_;
        next.links_ = receipt.links_;
        next.skipped_ = receipt.skipped_;
        next.incremental_ = receipt.incremental_;
        service_.store_->save(next, record_.state_);
        record_ = std::move(next);
    }
    void ArchiveReceiptService::Claim::finish(ReceiptState state, std::uint64_t published)
    {
        registered_ = false;
        auto r = std::move(record_);
        const auto previous = std::move(r.state_);
        r.finished_ = nowMs();
        r.expires_ = r.finished_ + retention_ms;
        r.state_ = receiptName(state);
        if (state != ReceiptState::failed || !utils::compression::comparisonError(r.error_))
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
    }
    void ArchiveReceiptService::Claim::commit() { finish(ReceiptState::committed, 0); }
    void ArchiveReceiptService::Claim::fail(std::uint64_t published, std::string_view error)
    {
        if (!published && utils::compression::comparisonError(error))
            record_.error_ = error;
        finish(published ? ReceiptState::partial : ReceiptState::failed, published);
    }
    auto ArchiveReceiptService::query(core::work::WorkManager& workers, std::int64_t owner,
                                      std::string id, std::stop_token stop)
        -> boost::cobalt::task<ArchiveStatus>
    {
        if (store_->capabilities().inline_access_)
            co_return get(owner, id);
        auto read = [&] { return get(owner, id); };
        co_return co_await core::work::run(workers, core::work::WorkKind::file, read, stop);
    }

    auto ArchiveReceiptService::get(std::int64_t owner, const std::string& id) -> ArchiveStatus
    {
        if (id.size() != 16)
            throw UploadError(Issue::invalid, "Invalid archive receipt ID");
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
            if (state == failed && utils::compression::comparisonError(row->error_))
                status.failure_ = row->error_;
            else if (row->error_ != receiptError(state))
                throw std::runtime_error("Invalid archive receipt error");
            status.state_ = state;
            if (state == committed)
                status.receipt_ =
                    ArchiveReceipt{row->size_,   row->extracted_,  row->files_,   row->directories_,
                                   row->digest_, row->links_,      row->skipped_, false,
                                   {},           row->incremental_};
            return status;
        }
        throw std::runtime_error("Unknown stored archive receipt state");
    }
} // namespace netdisk::service::transfer
