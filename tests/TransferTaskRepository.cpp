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
        using Name = repo::TaskNameResult;
        repo::TaskRateChange rate{active.info_.id_, active.sequence_, 0, 8192};
        check(store->setRate(2, rate, 1001) == Name::missing);
        check(store->setRate(1, rate, 1001) == Name::changed);
        check(store->setRate(1, rate, 1001) == Name::conflict);
        ++rate.expected_version_;
        check(store->setRate(1, rate, 1001) == Name::unchanged);
        repo::TaskNameChange name{active.info_.id_, active.sequence_, 0, "first"};
        check(store->renameTask(2, name, 1001) == Name::missing);
        ++name.sequence_;
        check(store->renameTask(1, name, 1001) == Name::stale);
        --name.sequence_;
        winners = 0;
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < 8; ++i)
                threads.emplace_back(
                    [&]
                    {
                        gate.arrive_and_wait();
                        if (store->renameTask(1, name, 1001) == Name::changed)
                            ++winners;
                    });
        }
        check(winners == 1);
        check(store->renameTask(1, name, 1001) == Name::conflict);
        name.expected_version_ = 1;
        check(store->renameTask(1, name, 1001) == Name::unchanged);
        active.phase_ = repo::TaskPhase::executing;
        active.info_.state_ = repo::TaskState::running;
        store->save(active);
        const auto named = store->find(1, name.id_, 1001).value();
        check(named.info_.display_name_ == "first" && named.info_.name_version_ == 1 &&
              named.revision_ == 1);
        name.name_.clear();
        check(store->renameTask(1, name, 1001) == Name::changed);
        name.expected_version_ = 2;
        name.name_ = "second";
        check(store->renameTask(1, name, 1001) == Name::changed);
        bool rejected = false;
        try
        {
            store->save(old);
        }
        catch (const std::runtime_error&)
        {
            rejected = true;
        }
        check(rejected);
        using enum repo::TaskVisibilityResult;
        auto ref = [](const repo::TransferTaskRecord& row)
        { return repo::TaskVisibilityChange{row.info_.id_, row.sequence_, row.revision_}; };
        check(store->setVisibility(1, {ref(active)}, true, 1001).front() == invalid);
        for (int owner = 1; owner <= 11; ++owner)
        {
            for (int i = 1; i <= 101; ++i)
            {
                auto r = task(owner, i);
                const bool skip = i == 1 || i == 101;
                if (skip)
                {
                    r.info_.conflict_ =
                        i == 1 ? netdisk::utils::compression::ArchiveConflictPolicy::skip
                               : netdisk::utils::compression::ArchiveConflictPolicy::
                                     overwrite_if_different;
                    r.info_.pull_protocol_ = repo::PeerProtocol::https;
                }
                check(store->insert(r));
                if (skip)
                {
                    check(store->find(owner, r.info_.id_, 1001)->info_.conflict_ ==
                          r.info_.conflict_);
                    r.info_.receipt_ = repo::ArchiveReceipt{8192, 4096, 2, 0, std::string(32, 'a')};
                    r.info_.receipt_->skipped_ =
                        netdisk::utils::compression::ArchiveSkipStats{1, 377};
                    if (i == 101)
                    {
                        auto& stats = *r.info_.receipt_->skipped_;
                        stats.policy_ = r.info_.conflict_;
                        stats.replaced_ = {1, 3719};
                    }
                }
                r.phase_ = repo::TaskPhase::finished;
                r.info_.state_ = repo::TaskState::succeeded;
                r.info_.finished_ = 1100;
                r.expires_ = 2100;
                store->save(r);
                if (skip)
                {
                    const auto copy = store->find(owner, r.info_.id_, 1101).value();
                    check(copy.info_.receipt_ == r.info_.receipt_ &&
                          copy.info_.conflict_ == r.info_.conflict_);
                }
                if (i == 1)
                {
                    const repo::TaskVisibilityChanges changes{ref(r)};
                    check(store->setVisibility(owner, changes, true, 1101).front() == changed);
                    check(store->setVisibility(owner, changes, true, 1101).front() == unchanged);
                    auto saved = store->find(owner, r.info_.id_, 1101).value();
                    check(saved.info_.hidden_ && saved.expires_ == r.expires_ &&
                          saved.revision_ == r.revision_);
                    check(store->setVisibility(owner + 1, changes, true, 1101).front() == missing);
                    check(store->setVisibility(owner, changes, false, 1101).front() == changed);
                    auto version = ref(r);
                    ++version.sequence_;
                    check(store->setVisibility(owner, {version}, true, 1101).front() ==
                          repo::TaskVisibilityResult::stale);
                    check(store->setVisibility(owner, changes, true, 1101).front() == changed);
                }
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
    check(item.info_.limit_ == 8192 && item.info_.limit_version_ == 1);
    check(sql->setRate(1, {item.info_.id_, item.sequence_, 1, 0}, 2200) ==
          repo::TaskNameResult::conflict);
    check(item.info_.display_name_ == "second" && item.info_.name_version_ == 3);
    check(item.info_.restored_ && item.info_.progress_incomplete_ &&
          item.info_.state_ == repo::TaskState::stopped);
    sql->recover(2300);
    check(sql->find(1, item.info_.id_, 2300)->expires_ == item.expires_);
    std::cout << "PASS SQLite task history and restart\n";
}
