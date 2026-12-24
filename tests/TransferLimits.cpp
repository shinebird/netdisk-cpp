#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"

#include <array>
#include <iostream>
#include <stdexcept>

#include <boost/asio/io_context.hpp>
#include <boost/cobalt/spawn.hpp>

namespace tx = netdisk::service::transfer;
using namespace std::chrono_literals;

void check(bool ok)
{
    if (!ok)
        throw std::runtime_error("Transfer limits check failed");
}
int main(int argc, char** argv)
{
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
