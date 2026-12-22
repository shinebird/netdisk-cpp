#include "netdisk-cpp/repository/generic/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"
#include "netdisk-cpp/repository/memory/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/sqlite/ArchiveReceiptRepository.hpp"

#include <atomic>
#include <barrier>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
    namespace repo = netdisk::repository;
    void check(bool condition)
    {
        if (!condition)
            throw std::runtime_error("Archive receipt contract violated");
    }

    auto receiving(std::int64_t owner, int index) -> repo::ArchiveReceiptRecord
    {
        repo::ArchiveReceiptRecord r;
        r.owner_ = owner;
        r.created_ = 1000;
        r.id_ = std::string(16, static_cast<char>(index));
        r.fingerprint_ = std::string(32, 'f');
        r.state_ = "RECEIVING";
        return r;
    }

    void testReceipts(repo::ArchiveReceiptStore& store)
    {
        auto active = receiving(1, 0);
        std::atomic_int winners{};
        std::barrier ready(8);
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < 8; ++i)
                threads.emplace_back(
                    [&]
                    {
                        ready.arrive_and_wait();
                        if (!store->insert(active))
                            ++winners;
                    });
        }
        check(winners == 1);
        auto other = active;
        other.fingerprint_[0] = 'x';
        check(store->insert(other) == active.fingerprint_);
        check(!store->find(2, active.id_, 1001));
        other.owner_ = 2;
        check(!store->insert(other));
        other.state_ = "PUBLISHING";
        other.digest_ = std::string(32, 'd');
        other.size_ = 377;
        store->save(other, "RECEIVING");
        auto row = store->find(2, other.id_, 1001);
        check(row && row->state_ == "PUBLISHING" && row->digest_.empty());
        other.state_ = "COMMITTED";
        other.finished_ = 1010;
        other.expires_ = 86401010;
        store->save(other, "PUBLISHING");
        bool stale = false;
        try
        {
            store->save(other, "PUBLISHING");
        }
        catch (const std::runtime_error&)
        {
            stale = true;
        }
        check(stale);
        row = store->find(2, other.id_, 1011);
        check(row && row->digest_ == other.digest_ && row->size_ == 377);

        // Equal timestamps must not evict an active entry or a more recent insertion.
        for (int owner = 1; owner <= 11; ++owner)
        {
            for (int i = 1; i <= repo::archive_owner_limit + 1; ++i)
            {
                auto r = receiving(owner, i);
                check(!store->insert(r));
                r.state_ = "FAILED";
                r.error_ = "UPLOAD_FAILED";
                r.finished_ = 1020;
                r.expires_ = 86401020;
                store->save(r, "RECEIVING");
            }
            check(!store->find(owner, receiving(owner, 1).id_, 1021));
            check(store->find(owner, receiving(owner, 2).id_, 1021).has_value());
        }
        check(!store->find(1, receiving(1, 2).id_, 1021));
        check(store->find(2, receiving(2, 2).id_, 1021).has_value());
        row = store->find(1, active.id_, 1021);
        check(row && row->state_ == "RECEIVING");
    }
} // namespace

auto main() -> int
{
    check(!repo::openDownloadStore("missing-download-directory", repo::OpenMode::existing));
    static std::chrono::steady_clock::time_point now;
    auto memory =
        pro::make_proxy<repo::ArchiveReceiptRepository, repo::memory::ArchiveReceiptRepository>(
            +[] { return now; });
    check(!memory->capabilities().persistent_ && memory->capabilities().inline_access_);
    testReceipts(memory);
    now += std::chrono::hours(24);
    memory->purge(0);
    check(!memory->find(11, receiving(11, 2).id_, 1021));
    std::cout << "PASS Memory archive receipts\n";
    auto db = std::make_shared<repo::sqlite::UploadDatabase>(":memory:", "test");
    auto sql =
        pro::make_proxy<repo::ArchiveReceiptRepository, repo::sqlite::ArchiveReceiptRepository>(db);
    check(sql->capabilities().persistent_ && !sql->capabilities().inline_access_);
    testReceipts(sql);
    sql->purge(86401020);
    check(!sql->find(11, receiving(11, 2).id_, 1021));
    std::cout << "PASS SQLite archive receipts\n";
}
