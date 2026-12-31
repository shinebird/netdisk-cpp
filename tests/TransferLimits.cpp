#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <stop_token>

#include <boost/asio/io_context.hpp>
#include <boost/cobalt/spawn.hpp>

namespace tx = netdisk::service::transfer;
using namespace std::chrono_literals;

void check(bool ok)
{
    if (!ok)
        throw std::runtime_error("Transfer limits check failed");
}

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;

    void sharedPolicy(bool split, bool shutdown)
    {
        constexpr unsigned count = 64;
        asio::io_context io;
        std::stop_source stop;
        tx::TransferResourceManager first(io.get_executor(), {}, stop.get_token());
        tx::TransferResourceManager second(io.get_executor(), {}, stop.get_token());
        auto policy = std::make_shared<tx::RatePolicy>(1);
        auto other = std::make_shared<tx::RatePolicy>(1);
        std::stop_source separate;
        std::array<std::stop_source, count> cancel{};
        std::atomic_uint cancelled{}, completed{};
        auto run = [&](unsigned i) -> cobalt::task<void>
        {
            auto& manager = split && i % 2 ? second : first;
            auto flow = manager.open(i + 1, tx::Direction::send, policy);
            check(flow.has_value());
            auto initial = co_await flow->acquire(1);
            initial.commit(1);
            try
            {
                auto grant = co_await flow->acquire(65536, cancel[i].get_token());
                check(!shutdown && i == count - 1 && grant.size() == 65536);
                grant.commit(377);
                ++completed;
            }
            catch (const boost::system::system_error& e)
            {
                check(e.code() == asio::error::operation_aborted &&
                      (cancel[i].stop_requested() || stop.stop_requested()));
                ++cancelled;
            }
        };
        auto finish = [](std::exception_ptr error)
        {
            if (error)
                std::rethrow_exception(error);
        };
        auto independent = [&]() -> cobalt::task<void>
        {
            auto flow = first.open(count + 1, tx::Direction::send, other);
            check(flow.has_value());
            try
            {
                co_await flow->consume(2, separate.get_token());
                check(false);
            }
            catch (const boost::system::system_error& e)
            {
                check(e.code() == asio::error::operation_aborted && separate.stop_requested());
            }
        };
        for (unsigned i = 0; i < count; ++i)
            cobalt::spawn(io, run(i), finish);
        io.poll();
        check(policy->pending_ == count && policy->waiting() && !other->waiting());
        cobalt::spawn(io, independent(), finish);
        io.poll();
        check(other->waiting() && other->pending_ == 1 && policy->pending_ == count);
        separate.request_stop();
        auto cancelTo = [&](unsigned begin, unsigned end)
        {
            for (auto i = begin; i < end; ++i)
                cancel[i].request_stop();
            std::future<void> worker;
            if (split)
                worker = std::async(std::launch::async, [&] { io.run_for(30ms); });
            const auto deadline = std::chrono::steady_clock::now() + 500ms;
            while ((cancelled != end || other->waiting()) && io.run_one_until(deadline))
                continue;
            if (worker.valid())
                worker.get();
            check(cancelled == end && policy->pending_ == count - end && policy->waiting());
            check(!other->waiting());
        };
        cancelTo(0, count / 2);
        cancelTo(count / 2, count - 1);
        if (shutdown)
            stop.request_stop();
        else
            policy->rate_ = 0;
        io.run_for(500ms);
        check(io.stopped() && !policy->waiting() && policy->pending_ == 0);
        check(completed == (shutdown ? 0U : 1U) && completed + cancelled == count);
        check(!first.statistics().sending_ && !second.statistics().sending_);
    }
} // namespace

int main(int argc, char** argv)
{
    sharedPolicy(false, false);
    sharedPolicy(true, false);
    sharedPolicy(true, true);
    check(tx::parseRate("100Mbps") == 12500000 && tx::parseRate("1MiB/s") == 1048576 &&
          tx::parseRate("512K") == 524288);
    for (auto bad : {"-1", "18446744073709551615G", "1MBPS", "1.2M", ""})
    {
        bool rejected = false;
        try
        {
            tx::parseRate(bad);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        check(rejected);
    }
    tx::TokenBucket budget;
    auto now = tx::TokenBucket::Clock::time_point{};
    budget.refill(13, now);
    check(budget.available() == 1);
    budget.charge(1);
    for (unsigned i = 1; i <= 76; ++i)
        budget.refill(13, now + i * 1ms);
    check(budget.available() == 0);
    budget.refill(13, now + 77ms);
    check(budget.available() == 1);
    budget.refill(0, now + 1s);
    budget.refill(tx::max_rate, now + 2s);
    check(budget.available() == 1048576);
    budget.charge(1048576);
    budget.refill(tx::max_rate, now + 2500ms);
    check(budget.available() == 1048576);
    budget.refill(100, now + 60s);
    check(budget.available() == 10);
    boost::asio::io_context io;
    tx::TransferResourceManager manager(io.get_executor(), {1, 0, 0, 0, 2, 1, 1});
    auto a = manager.open(1, tx::Direction::send);
    check(a && !manager.open(1, tx::Direction::receive));
    auto b = manager.open(2, tx::Direction::send);
    check(b && !manager.open(3, tx::Direction::send));
    auto receiver = manager.open(4, tx::Direction::receive);
    check(receiver && !manager.open(5, tx::Direction::receive));
    const auto snapshot = manager.statistics();
    check(snapshot.sending_ == 2 && snapshot.receiving_ == 1 && snapshot.rejected_send_ == 1 &&
          snapshot.rejected_receive_ == 1 && snapshot.rejected_user_ == 1 &&
          snapshot.limits_.per_user_ == 1 && snapshot.limits_.send_ == 1);
    receiver.reset();
    b.reset();
    check(manager.statistics().receiving_ == 0 && manager.statistics().sending_ == 1);
    check(manager.open(3, tx::Direction::send).has_value());
    std::stop_source stop;
    bool cancelled = false;
    auto wait = [&]() -> boost::cobalt::task<void>
    {
        try
        {
            co_await a->consume(1048576, stop.get_token());
        }
        catch (const boost::system::system_error&)
        {
            cancelled = stop.stop_requested();
        }
    };
    auto finish = [](std::exception_ptr ex)
    {
        if (ex)
            std::rethrow_exception(ex);
    };
    boost::cobalt::spawn(io, wait(), finish);
    io.poll();
    stop.request_stop();
    io.run_for(500ms);
    check(cancelled);
    io.restart();
    bool done = false;
    auto speed = [&]() -> boost::cobalt::task<void>
    {
        co_await a->consume(1048576);
        done = true;
    };
    boost::cobalt::spawn(io, speed(), finish);
    io.poll();
    check(!done);
    manager.update({});
    io.run_for(500ms);
    check(done);
    if (argc == 2 && std::string_view(argv[1]) == "--window")
    {
        io.restart();
        constexpr std::uint64_t rate = 1048576;
        manager.update({rate});
        using Clock = tx::TokenBucket::Clock;
        const auto begin = Clock::now() + 1s, end = begin + 30s;
        std::array<std::uint64_t, 4> counts{};
        auto run = [&](unsigned i) -> boost::cobalt::task<void>
        {
            // Three ready streams from one owner must share one user's allocation.
            auto flow = manager.open(i < 3 ? 100 : 200, tx::Direction::send);
            check(flow.has_value());
            for (;;)
            {
                auto grant = co_await flow->acquire(rate);
                const auto time = Clock::now();
                if (time >= end)
                    break;
                if (time >= begin)
                    counts[i] += grant.size();
                grant.commit(grant.size());
            }
        };
        for (unsigned i = 0; i < counts.size(); ++i)
            boost::cobalt::spawn(io, run(i), finish);
        io.run();
        double sum = 0;
        for (unsigned i = 0; i < counts.size(); ++i)
        {
            double share = double(counts[i]) / (30 * rate);
            std::cout << "stream " << i << " share " << share << '\n';
            sum += share;
            const double expected = i < 3 ? 1. / 6 : .5;
            check(.9 * expected <= share && share <= 1.1 * expected);
        }
        std::cout << "30 second utilization " << sum << '\n';
        check(sum >= .95 && sum <= 1.05);
    }
    std::cout << "Transfer limits passed\n";
}
