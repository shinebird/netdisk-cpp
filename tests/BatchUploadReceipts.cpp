#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"

#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/spawn.hpp>

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    using Receipts = netdisk::service::http::BatchUploadReceipts;

    struct Recorder final : Receipts::Subscriber
    {
            std::vector<Receipts::Id> ordinals_;
            std::function<void()> on_close_;
            bool closed_{};
            void publish([[maybe_unused]] Receipts::Id session_id, Receipts::Id ordinal) override
            {
                ordinals_.push_back(ordinal);
            }
            void close() override
            {
                closed_ = true;
                if (on_close_)
                {
                    on_close_();
                }
            }
    };

    void require(bool condition, const char* reason)
    {
        if (!condition)
        {
            throw std::runtime_error(reason);
        }
    }

    // The caller and the receipt strand have distinct queues. Wait for the actual state change
    // instead of assuming that a post to the caller also drains the receipt strand.
    auto waitUntil(std::function<bool()> ready, const char* reason) -> cobalt::task<void>
    {
        asio::steady_timer timer(co_await cobalt::this_coro::executor);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ready())
        {
            require(std::chrono::steady_clock::now() < deadline, reason);
            timer.expires_after(std::chrono::milliseconds(1));
            co_await timer.async_wait(cobalt::use_op);
        }
    }

    auto verify(std::shared_ptr<Receipts> receipts) -> cobalt::task<void>
    {
        auto first = std::make_shared<Recorder>();
        const auto session_id = co_await receipts->attach(1, first);
        auto other = std::make_shared<Recorder>();
        static_cast<void>(co_await receipts->attach(2, other));
        co_await receipts->resume(other, session_id);
        co_await receipts->publish(2, session_id, 1);
        require(first->ordinals_.empty() && other->ordinals_.empty(), "Receipt crossed accounts");
        require(!static_cast<bool>(co_await receipts->fileStarted(2, session_id)),
                "Foreign upload obtained receipt callback");
        auto next = co_await receipts->fileStarted(1, session_id);
        require(static_cast<bool>(next), "Missing callback for attached session");
        // Keep the single I/O thread busy until the bounded queue has filled.
        constexpr int burst = 1024;
        for (int i = 0; i < burst; ++i)
        {
            next();
        }
        co_await waitUntil([&first] { return first->closed_; },
                           "Full queue did not close the subscriber");
        next(); // While disconnected, the file still counts towards the upload ordinal.
        auto second = std::make_shared<Recorder>();
        static_cast<void>(co_await receipts->attach(1, second));
        co_await receipts->resume(second, session_id);
        receipts->detach(first); // Late cleanup from the original connection.
        next();
        co_await waitUntil([&second] { return !second->ordinals_.empty(); },
                           "Missing first resumed receipt");
        co_await receipts->publish(1, session_id, burst + 3);
        require(second->ordinals_ == std::vector<Receipts::Id>{burst + 2, burst + 3},
                "Reconnect replayed stale receipts or lost its subscription");
        // Fill the old queue while resume() is replacing its subscriber. The queued drain
        // must see the new generation and must not close it for the previous overflow.
        auto third = std::make_shared<Recorder>();
        static_cast<void>(co_await receipts->attach(1, third));
        second->on_close_ = [&next]
        {
            for (int i = 0; i < burst; ++i)
            {
                next();
            }
        };
        co_await receipts->resume(third, session_id);
        receipts->detach(second);
        next();
        co_await waitUntil([&third] { return third->closed_ || !third->ordinals_.empty(); },
                           "Missing second resumed receipt");
        require(!third->closed_ && third->ordinals_ == std::vector<Receipts::Id>{2 * burst + 3},
                "Queued receipts or overflow crossed the binding change");
    }
} // namespace

auto main() -> int
{
    asio::io_context context(1);
    auto receipts = std::make_shared<Receipts>(context.get_executor());
    std::exception_ptr failure;
    cobalt::spawn(context, verify(receipts),
                  [&](std::exception_ptr error) -> void { failure = std::move(error); });
    context.run();
    if (failure)
    {
        try
        {
            std::rethrow_exception(failure);
        }
        catch (const std::exception& error)
        {
            std::cerr << error.what() << '\n';
        }
        return 1;
    }
    std::cout << "PASS: bounded receipt overflow, stale detach, resumed upload ordinals\n";
}
