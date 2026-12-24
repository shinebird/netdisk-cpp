#include "netdisk-cpp/client/ServerStatusClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/service/websocket/StatusObserver.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ServerStatus.hpp"
#endif

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::client
{
    namespace ws = service::websocket;
    namespace cobalt = boost::cobalt;

    namespace
    {
        auto pauseWatch(unsigned seconds, std::stop_token stop) -> cobalt::task<void>
        {
            auto ex = co_await cobalt::this_coro::executor;
            auto timer =
                std::make_shared<boost::asio::steady_timer>(ex, std::chrono::seconds(seconds));
            std::stop_callback cancel(stop, [timer, ex]
                                      { boost::asio::post(ex, [timer] { timer->cancel(); }); });
            co_await timer->async_wait(cobalt::use_op);
        }
    } // namespace

    auto serverStatus(const ClientOptions& options, std::string password, StatusOptions mode,
                      StatusConsumer consume) -> cobalt::task<void>
    {
        validateOptions(options);
        auto token = co_await service::http::login(options, password);
        password.clear();
        auto query = &service::http::serverStatus;
#ifdef NETDISK_ENABLE_GRPC
        if (options.protocol_ == Protocol::grpc)
            query = &service::grpc::serverStatus;
#endif
        // Authenticate the selected control protocol before opening the common notification
        // channel.
        auto initial = co_await query(options, token);
        auto stop = options.stop_;
        if (!mode.watch_ || mode.poll_)
        {
            consume(initial);
            if (!mode.watch_)
                co_return;
            for (std::uint64_t i = 1; (!mode.count_ || i < mode.count_) && !stop.stop_requested();
                 ++i)
            {
                co_await pauseWatch(2, stop);
                auto next = co_await query(options, token);
                consume(next);
            }
            co_return;
        }
        auto ex = co_await cobalt::this_coro::executor;
        std::unique_ptr<ws::StatusObserver> observer;
        std::uint64_t received{}, sequence{};
        unsigned retries{};
        while (!stop.stop_requested())
        {
            std::optional<service::runtime::ServerStatus> next;
            try
            {
                if (!observer)
                {
                    observer = std::make_unique<ws::StatusObserver>(ex, options);
                    co_await observer->subscribe(token);
                }
                next = co_await observer->next();
            }
            catch (const boost::system::system_error& e)
            {
                if (stop.stop_requested() || !ws::interrupted(e.code()) || retries >= 3)
                    throw;
            }
            if (!next)
            {
                observer.reset();
                co_await pauseWatch(1U << retries++, stop);
                continue;
            }
            if (next->instance_ != initial.instance_ || next->sequence_ < sequence)
                throw std::runtime_error("Server status stream changed");
            // Reconnecting within the same sample interval can replay the last snapshot.
            if (next->sequence_ == sequence)
                continue;
            retries = 0;
            sequence = next->sequence_;
            consume(*next);
            if (++received == mode.count_)
            {
                co_await observer->close();
                co_return;
            }
        }
    }
} // namespace netdisk::client
