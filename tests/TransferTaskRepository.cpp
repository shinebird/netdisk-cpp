#include "netdisk-cpp/repository/memory/TransferTaskRepository.hpp"
#include "netdisk-cpp/repository/sqlite/TransferTaskRepository.hpp"

#include <atomic>
#include <barrier>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
    namespace repo = netdisk::repository;
    void check(bool result)
    {
        if (!result)
            throw std::runtime_error("Transfer task contract violated");
    }
    auto task(int owner, int index) -> repo::TransferTaskRecord
    {
        repo::TransferTaskRecord row;
        row.info_.created_ = 1000;
        row.info_.id_ = std::to_string(index);
        row.info_.id_.insert(0, 32 - row.info_.id_.size(), '0');
        row.owner_ = owner;
        return row;
    }
    void exercise(repo::TransferTaskStore& store)
    {
        store->recover(1000);
        std::atomic_int winners{};
        std::barrier gate(8);
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < 8; ++i)
                threads.emplace_back(
                    [&]
                    {
                        auto row = task(1, 0);
                        gate.arrive_and_wait();
                        if (store->insert(row))
                            ++winners;
                    });
        }
        check(winners == 1);
        auto active = store->find(1, task(1, 0).info_.id_, 1001).value();
        check(!store->find(2, active.info_.id_, 1001));
        auto old = active;
        active.phase_ = repo::TaskPhase::executing;
        active.info_.state_ = repo::TaskState::running;
        store->save(active);
        bool stale = false;
        try
        {
            store->save(old);
        }
        catch (const std::runtime_error&)
        {
            stale = true;
        }
        check(stale);
        for (int owner = 1; owner <= 11; ++owner)
        {
            for (int i = 1; i <= 101; ++i)
            {
                auto r = task(owner, i);
                check(store->insert(r));
                r.phase_ = repo::TaskPhase::finished;
                r.info_.state_ = repo::TaskState::succeeded;
                r.info_.finished_ = 1100;
                r.expires_ = 2100;
                store->save(r);
            }
            auto rows = store->list(owner, 1101);
            check(rows.size() == (owner == 1 ? 101 : 100) &&
                  rows.front().info_.id_ == task(owner, 101).info_.id_);
            check(!store->find(owner, task(owner, 1).info_.id_, 1101));
        }
        check(store->list(1, 1102).size() == 1 && store->list(2, 1102).size() == 100);
        check(store->list(11, 2100).empty());
        store->purge(2100);
        check(store->find(1, active.info_.id_, 2100).has_value());
    }
} // namespace
auto main() -> int
{
    auto memory =
        pro::make_proxy<repo::TransferTaskRepository, repo::memory::TransferTaskRepository>();
    exercise(memory);
    std::cout << "PASS memory task history\n";
    auto db = std::make_shared<repo::sqlite::UploadDatabase>(":memory:", "users");
    auto sql =
        pro::make_proxy<repo::TransferTaskRepository, repo::sqlite::TransferTaskRepository>(db);
    exercise(sql);
    sql->recover(2200);
    auto item = sql->find(1, task(1, 0).info_.id_, 2200).value();
    check(item.info_.restored_ && item.info_.progress_incomplete_ &&
          item.info_.state_ == repo::TaskState::stopped);
    sql->recover(2300);
    check(sql->find(1, item.info_.id_, 2300)->expires_ == item.expires_);
    std::cout << "PASS SQLite task history and restart\n";
}
