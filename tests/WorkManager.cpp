#include "netdisk-cpp/core/work/LoadMonitor.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt/spawn.hpp>

namespace netdisk::core::work
{
    // Only this single-threaded test owns the scheduler. No production load override.
    struct WorkManagerTest
    {
            static void tick(WorkManager& manager, std::chrono::steady_clock::time_point time,
                             unsigned load)
            {
                WorkManager::applyLoad(*manager.scheduler_, time, load);
            }
    };
} // namespace netdisk::core::work

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    using namespace netdisk::core::work;

    void require(bool ok, const char* reason)
    {
        if (!ok)
            throw std::runtime_error(reason);
    }

    void finish(std::exception_ptr error)
    {
        if (error)
            std::rethrow_exception(error);
    }

    void admission(WorkOptions options = {})
    {
        asio::io_context io;
        WorkManager manager(io.get_executor(), options);
        const auto limit = options.general_capacity_ + options.general_waiting_;
        const auto strand = asio::make_strand(io);
        std::vector<WorkPermit> held;
        std::stop_source stop;
        unsigned rejected{}, cancelled{}, stopped{};
        auto request = [&](unsigned index) -> cobalt::task<void>
        {
            try
            {
                auto permit = co_await manager.acquire(WorkKind::file, (index == 2 || index == 10)
                                                                           ? stop.get_token()
                                                                           : std::stop_token{});
                require(strand.running_in_this_thread(), "wrong continuation");
                if (index < 2)
                    held.push_back(std::move(permit));
            }
            catch (const WorkException& error)
            {
                if (error.code() == WorkError::busy)
                    ++rejected;
                else if (error.code() == WorkError::cancelled)
                    ++cancelled;
                else if (error.code() == WorkError::stopping)
                    ++stopped;
                else
                    throw;
            }
        };
        for (unsigned i = 0; i <= limit; ++i)
            cobalt::spawn(strand, request(i), finish);
        io.poll();
        auto s = manager.statistics().general_;
        require(s.running_ == 2 && s.queued_ == 2 && s.waiting_ == options.general_waiting_ &&
                    s.submitted_ == limit && s.rejected_ == 1 && rejected == 1,
                "capacity");
        std::jthread cancel([&] { stop.request_stop(); });
        cancel.join();
        io.poll();
        require(cancelled == 2, "queue cancellation");
        held.pop_back();
        io.poll();
        require(manager.statistics().general_.completed_ == limit - 3, "resume queue");
        for (unsigned i = 0; i < 3; ++i)
            cobalt::spawn(strand, request(i + 3), finish);
        io.poll_one();
        manager.requestStop();
        held.clear();
        io.run();
        s = manager.statistics().general_;
        require(!s.running_ && !s.waiting_ && !s.queued_ && stopped > 0, "shutdown");
        require(s.submitted_ == s.completed_ + s.cancelled_ + s.failed_, "lease accounting");
    }

    void admissionLimits()
    {
        admission();
        admission({.general_waiting_ = 9});
        admission({.general_waiting_ = 12});
        try
        {
            WorkOptions{.general_waiting_ = std::numeric_limits<unsigned>::max()}.validate();
        }
        catch (const std::invalid_argument&)
        {
            return;
        }
        throw std::runtime_error("worker waiting capacity overflow");
    }

    void admittedFiles()
    {
        asio::io_context io;
        WorkManager manager(io.get_executor());
        std::vector<WorkPermit> held;
        unsigned busy{};
        bool hold = true;
        auto request = [&](WorkKind kind, WorkPolicy policy) -> cobalt::task<void>
        {
            try
            {
                auto permit = co_await manager.acquire(kind, {}, policy);
                if (hold)
                    held.push_back(std::move(permit));
            }
            catch (const WorkException& e)
            {
                require(e.code() == WorkError::busy, "unexpected admission error");
                ++busy;
            }
        };
        for (unsigned i = 0; i < 12; ++i)
            cobalt::spawn(io, request(WorkKind::file, WorkPolicy::requires_worker), finish);
        io.poll();
        cobalt::spawn(io, request(WorkKind::file, WorkPolicy::requires_worker), finish);
        cobalt::spawn(io, request(WorkKind::compute, WorkPolicy::admitted_transfer), finish);
        io.poll();
        require(busy == 2, "transfer tail accepted unrelated work");
        for (unsigned i = 0; i < 5; ++i)
            cobalt::spawn(io, request(WorkKind::file, WorkPolicy::admitted_transfer), finish);
        io.poll();
        const auto peak = manager.statistics().general_;
        require(busy == 3 && peak.submitted_ == 16 && peak.waiting_ == 12 && peak.running_ == 2 &&
                    peak.queued_ == 2,
                "admitted transfer bound");
        hold = false;
        held.clear();
        io.run();
        const auto done = manager.statistics().general_;
        require(done.completed_ == 16 && done.rejected_ == 3 && !done.waiting_ && !done.queued_ &&
                    !done.running_,
                "transfer tail did not drain");
    }

    void load()
    {
        using namespace std::chrono_literals;
        LoadMonitor monitor;
        auto now = LoadMonitor::Clock::time_point{};
        auto times = LoadMonitor::parseCpuLine("cpu  10 20 30 40 5 0 1 2 10 20");
        require(times && times->idle_ == 45 && times->total_ == 108, "Linux cpu");
        require(!LoadMonitor::parseCpuLine("cpu0 12 2") &&
                    !LoadMonitor::parseCpuLine("cpu 1 2 3 ? 4 5 6 7"),
                "invalid Linux cpu");
        require(!monitor.sample(now, times), "baseline");
        require(monitor.sample(now += 1s, CpuTimes{60, 208}) == 8500, "busy ratio");
        require(!monitor.sample(now += 1500ms, CpuTimes{75, 308}), "late");
        require(!monitor.sample(now += 1s, CpuTimes{50, 409}), "counter rollback");
        require(!monitor.sample(now += 1s, std::nullopt), "missing");
        require(!monitor.sample(now += 1s, CpuTimes{75, 550}), "rebaseline");
        require(monitor.sample(now += 2s, CpuTimes{125, 750}, 5s) == 7500, "display sample");
        require(!monitor.sample(now += 6s, CpuTimes{135, 850}, 5s), "display gap");
        AutoController controller;
        auto tick = [&](std::optional<unsigned> value, unsigned pending = 1)
        { return controller.update(now += 1s, value, pending); };
        for (int i = 0; i < 60; ++i)
            require(tick(i % 2 ? 8400 : 8600) == 2, "oscillation");
        for (int i = 0; i < 4; ++i)
            require(tick(9000) == 2, "short peak");
        require(tick(std::nullopt) == 2, "missing resets");
        for (int i = 0; i < 4; ++i)
            require(tick(8500) == 2, "high streak");
        require(tick(8500) == 1 && controller.cooldown(now) == 30, "shrink");
        for (int i = 0; i < 29; ++i)
            require(tick(4000) == 1, "cooldown");
        require(tick(5500, 0) == 1 && tick(5500) == 2, "low with demand");
        for (int i = 0; i < 30; ++i)
            require(tick(7000) == 2, "middle");
        for (int i = 0; i < 5; ++i)
            tick(9000);
        for (int i = 0; i < 30; ++i)
            require(tick(6500) == 1, "hold");
        for (int i = 0; i < 14; ++i)
            require(tick(4000) == 1, "short low");
        require(tick(4000) == 2, "low threshold");
    }

    void modes()
    {
        using namespace std::chrono_literals;
        asio::io_context io;
        WorkManager manager(io.get_executor(), {.mode_ = WorkMode::compact});
        WorkManager other(io.get_executor());
        manager.start();
        require(manager.statistics().general_.threads_ == 1, "compact");
        auto task = [&]() -> cobalt::task<void>
        {
            {
                auto lease = co_await manager.acquire(WorkKind::upload);
                require(manager.trySetMode(WorkMode::automatic) == ModeChangeResult::busy, "busy");
            }
            require(manager.trySetMode(WorkMode::shared) == ModeChangeResult::applied, "shared");
            require(manager.trySetMode(WorkMode::shared) == ModeChangeResult::unchanged,
                    "unchanged");
            auto where = [&] { return io.get_executor().running_in_this_thread(); };
            require(!co_await run(manager, WorkKind::file, where, {}, WorkPolicy::shareable),
                    "file isolation");
            require(!co_await run(manager, WorkKind::compute, where), "compute default");
            require(co_await run(manager, WorkKind::compute, where, {}, WorkPolicy::shareable),
                    "shared light");
            require(manager.statistics().shared_tasks_ == 1, "shared count");
            require(manager.trySetMode(WorkMode::dedicated) == ModeChangeResult::applied,
                    "dedicated");
            {
                auto first = co_await manager.acquire(WorkKind::file);
                auto second = co_await manager.acquire(WorkKind::file);
                require(manager.statistics().general_.running_ == 2, "grow worker");
            }
            require(manager.trySetMode(WorkMode::automatic) == ModeChangeResult::applied, "auto");
        };
        cobalt::spawn(io, task(), finish);
        io.run_for(2300ms);
        const auto s = manager.statistics();
        require(s.last_adjustment_ == "manual" && other.statistics().last_adjustment_ == "startup",
                "adjustment scope");
        require(s.mode_changes_ == 3 && other.statistics().mode_changes_ == 0, "separate managers");
#if defined(_WIN32) || defined(__linux__)
        require(s.cpu_busy_ && *s.cpu_busy_ <= 10000, "real load");
#endif
        std::cout << "PASS mode transitions, real load (basis points) " << s.cpu_busy_.value_or(0)
                  << '\n';
        manager.requestStop();
        require(manager.trySetMode(WorkMode::compact) == ModeChangeResult::stopping, "stopped");
        io.run();
    }

    void cancelSlot()
    {
        asio::io_context io;
        WorkManager manager(io.get_executor());
        asio::cancellation_signal signal;
        std::vector<WorkPermit> active;
        unsigned cancelled{};
        auto hold = [&]() -> cobalt::task<void>
        { active.push_back(co_await manager.acquire(WorkKind::login)); };
        cobalt::spawn(io, hold(), finish);
        io.poll();
        cobalt::spawn(io, hold(),
                      asio::bind_cancellation_slot(signal.slot(),
                                                   [&](std::exception_ptr error)
                                                   {
                                                       if (error)
                                                           ++cancelled;
                                                   }));
        io.poll();
        require(manager.statistics().login_.waiting_ == 1, "missing slot waiter");
        signal.emit(asio::cancellation_type::all);
        io.poll();
        require(cancelled == 1 && manager.statistics().login_.waiting_ == 0,
                "cancelled slot remained queued");
        active.clear();
        require(manager.statistics().login_.running_ == 0, "lease leaked after cancellation");
        // Releasing the last permit also releases the last io_context work guard.
        if (io.stopped())
            io.restart();
        cobalt::spawn(io, hold(), finish);
        io.poll();
        require(active.size() == 1, "slot unavailable after cancel");
        active.clear();
        io.run();
        auto s = manager.statistics().login_;
        require(!s.running_ && s.completed_ == 2 && s.cancelled_ == 1, "slot accounting");
    }

    void fairArchive()
    {
        asio::io_context io;
        WorkManager manager(io.get_executor(), {.archive_threads_ = 1});
        std::vector<WorkPermit> held;
        std::vector<unsigned> order;
        auto take = [&](WorkKind kind, unsigned index) -> cobalt::task<void>
        {
            auto slot = co_await manager.acquire(kind);
            if (!index)
                held.push_back(std::move(slot));
            else
                order.push_back(index);
        };
        cobalt::spawn(io, take(WorkKind::stream_output, 0), finish);
        cobalt::spawn(io, take(WorkKind::stream_output, 1), finish);
        cobalt::spawn(io, take(WorkKind::stream_output, 2), finish);
        cobalt::spawn(io, take(WorkKind::cached_directory, 3), finish);
        cobalt::spawn(io, take(WorkKind::stream_input, 4), finish);
        io.poll();
        require(manager.statistics().archive_.waiting_ == 4, "archive admission");
        held.clear();
        io.run();
        require(order == std::vector<unsigned>{4, 3, 1, 2}, "archive rotation and FIFO");
    }

    void races()
    {
        // Race foreign-thread cancellation with permit return. Every completion must run once.
        for (int round = 0; round < 30; ++round)
        {
            asio::io_context io;
            const unsigned count = round % 2 == 0 ? 12 : 16;
            WorkManager manager(io.get_executor(),
                                {.mode_ = WorkMode::compact, .general_waiting_ = count - 4});
            std::vector<WorkPermit> held;
            std::stop_source stop;
            std::atomic_uint completed{};
            auto wait = [&](unsigned index) -> cobalt::task<void>
            {
                try
                {
                    auto lease = co_await manager.acquire(
                        WorkKind::file, index ? stop.get_token() : std::stop_token{});
                    if (!index)
                        held.push_back(std::move(lease));
                }
                catch (const WorkException& error)
                {
                    require(error.code() == WorkError::cancelled, "cancel race");
                }
                ++completed;
            };
            for (unsigned i = 0; i < count; ++i)
                cobalt::spawn(io, wait(i), finish);
            io.poll();
            {
                std::jthread cancel([&] { stop.request_stop(); });
                std::jthread other([&] { io.run(); });
                held.clear();
                io.run();
            }
            auto s = manager.statistics().general_;
            require(completed == count && s.completed_ + s.cancelled_ == count && !s.running_ &&
                        !s.queued_ && !s.waiting_,
                    "completion count");
        }
    }

    void shrink()
    {
        using namespace std::chrono_literals;
        asio::io_context io;
        WorkManager manager(io.get_executor());
        std::vector<WorkPermit> active;
        auto take = [&]() -> cobalt::task<void>
        { active.push_back(co_await manager.acquire(WorkKind::file)); };
        for (int i = 0; i < 3; ++i)
            cobalt::spawn(io, take(), finish);
        io.poll();
        auto now = std::chrono::steady_clock::now();
        for (int i = 0; i < 5; ++i)
            WorkManagerTest::tick(manager, now += 1s, 9000);
        auto s = manager.statistics();
        require(s.general_.target_ == 1 && s.general_.running_ == 2 && s.reason_ == "high-load",
                "non-preemptive shrink");
        active.pop_back();
        io.poll();
        s = manager.statistics();
        require(s.general_.threads_ == 1 && s.general_.running_ == 1 && s.general_.queued_ == 1,
                "shrink blocks new grants");
        active.clear();
        io.poll();
        require(active.size() == 1, "resume on primary");
        for (int i = 0; i < 30; ++i)
            WorkManagerTest::tick(manager, now += 1s, 4000);
        cobalt::spawn(io, take(), finish);
        for (int i = 0; i < 100 && active.size() < 2; ++i)
            io.run_for(10ms);
        s = manager.statistics();
        require(s.target_changes_ == 2 && s.reason_ == "low-load" && active.size() == 2 &&
                    s.general_.threads_ == 2,
                "restore on demand");
        WorkManagerTest::tick(manager, now += 1s, 6000);
        require(manager.statistics().last_adjustment_ == "low-load", "retain adjustment reason");
        active.clear();
        io.run();
        require(s.general_.averageWait() <= s.general_.max_wait_ && s.general_.dispatched_ == 4,
                "wait metrics");
    }

    void resume()
    {
        asio::io_context io;
        auto strand = asio::make_strand(io);
        WorkManager manager(io.get_executor());
        auto task = [&]() -> cobalt::task<void>
        {
            auto thread =
                co_await run(manager, WorkKind::file, [] { return std::this_thread::get_id(); });
            require(thread != std::this_thread::get_id() && strand.running_in_this_thread(),
                    "worker affinity");
            try
            {
                co_await run(manager, WorkKind::login, [] { throw std::invalid_argument("test"); });
                require(false, "lost exception");
            }
            catch (const std::invalid_argument&)
            {
                require(strand.running_in_this_thread(), "error affinity");
            }
            require(co_await run(manager, WorkKind::login, [] { return 42; }) == 42,
                    "reuse after failure");
        };
        cobalt::spawn(strand, task(), finish);
        io.run();
        auto stats = manager.statistics().login_;
        require(stats.completed_ == 1 && stats.failed_ == 1 && !stats.running_,
                "failed task counts");
    }
} // namespace

auto main() -> int
{
    try
    {
        load();
        modes();
        admissionLimits();
        admittedFiles();
        resume();
        cancelSlot();
        fairArchive();
        shrink();
        races();
        std::cout << "PASS archive rotation, FIFO and 30 concurrent cancellation rounds\n";
        std::cout
            << "PASS admission, cancellation, completion, worker affinity and exception recovery\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
