#include "PreflightControl.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/websocket/TaskObserver.hpp"

#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#endif

#include <chrono>
#include <stdexcept>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>

namespace netdisk::client
{
    namespace
    {
        namespace tx = service::transfer;
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        using namespace std::chrono_literals;
        auto validProgress(const tx::PreflightProgress& p) -> bool
        {
            const auto& phase = p.phase_;
            return (p.state_ == "RESERVED" || p.state_ == "RUNNING" || p.state_ == "CANCELLING" ||
                    p.terminal()) &&
                   (phase == "preparing" || phase == "indexing_links" ||
                    phase == "resolving_links" || phase == "enumerating" ||
                    phase == "checking_destination" || phase == "selecting_candidates" ||
                    phase == "hashing_source" || phase == "hashing_destination" ||
                    phase == "signing" || phase == "matching" || phase == "estimating" ||
                    phase == "validating" || phase == "comparing" || phase == "scanning" ||
                    phase == "comparing_content" || phase == "finalizing");
        }
        auto control(const ClientOptions& options, const std::string& token,
                     std::string_view action, const std::string& value)
        {
#ifdef NETDISK_ENABLE_GRPC
            if (options.protocol_ == Protocol::grpc)
                return service::grpc::preflightControl(options, token, action, value);
#endif
            return service::http::preflightControl(options, token, action, value);
        }
        struct Observer final : service::websocket::TaskConnection
        {
                Observer(const cobalt::executor& ex, const ClientOptions& options)
                    : TaskConnection(ex, options, 16384)
                {
                }
                auto watch(const std::string& token, const std::string& id,
                           const tx::ProgressSink& publish) -> cobalt::task<void>
                {
                    co_await open(token, "/webSocket/transferTasks/websocket");
                    boost::json::object command{
                        {     "action", "subscribePreflight"},
                        {    "version",                    1},
                        {"preflightId",                   id}
                    };
                    co_await send(command);
                    for (;;)
                    {
                        auto message = co_await receive(25s);
                        if (message.at("type") == "heartbeat")
                            continue;
                        if (message.at("type") != "preflight")
                            throw std::runtime_error("Invalid progress message");
                        auto p = service::http::decodeProgress(message.as_object());
                        publish(p);
                        if (p.terminal())
                            co_return;
                    }
                }
        };
        auto observe(asio::executor_arg_t, cobalt::executor ex, ClientOptions options,
                     const std::string& token, const std::string& id, tx::ProgressSink publish,
                     bool wss) -> cobalt::promise<void>
        {
            // A progress channel is optional. Its failure must not restart the scan.
            if (wss)
            {
                try
                {
                    Observer observer(ex, options);
                    co_await observer.watch(token, id, publish);
                    co_return;
                }
                catch (const std::exception&)
                {
                }
            }
            while (!options.stop_.stop_requested())
            {
                try
                {
                    auto status = co_await control(options, token, "status", id);
                    if (!status)
                        co_return;
                    publish(*status);
                    if (status->terminal())
                        co_return;
                }
                catch (const std::exception&)
                {
                    co_return;
                }
                asio::steady_timer timer(ex, 1s);
                std::stop_callback cancel(options.stop_, [&] { timer.cancel(); });
                if (options.stop_.stop_requested())
                    co_return;
                auto [ec] = co_await timer.async_wait(asio::as_tuple(cobalt::use_op));
                if (ec)
                    co_return;
            }
        }
    } // namespace
    auto controlledPreflight(const ClientOptions& options, const std::string& token,
                             std::string kind, PreflightAction operation,
                             tx::PreflightSession* parent) -> cobalt::task<tx::PreflightReport>
    {
        auto reservation = co_await control(options, token, "open", kind);
        if (options.compare_content_ && (!reservation || reservation->content_version_ != 1))
        {
            if (reservation)
            {
                auto discarded = co_await control(options, token, "cancel", reservation->id_);
                (void)discarded;
            }
            co_return tx::unavailablePreflight("CONTENT_CHECK_UNSUPPORTED");
        }
        if (!reservation)
        {
            const std::string empty;
            try
            {
                co_return co_await operation(empty);
            }
            catch (...)
            {
                if (options.stop_.stop_requested())
                {
                    if (parent)
                        parent->unconfirmed();
                    else if (options.preflight_progress_)
                    {
                        tx::PreflightProgress p;
                        p.kind_ = kind;
                        p.state_ = "CANCELLING";
                        p.remote_unconfirmed_ = true;
                        options.preflight_progress_(p);
                    }
                }
                throw;
            }
        }
        const auto& id = reservation->id_;
        if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos ||
            !validProgress(*reservation) || reservation->kind_ != kind ||
            reservation->state_ != "RESERVED")
            throw std::runtime_error("Invalid preflight reservation");
        auto ex = co_await cobalt::this_coro::executor;
        std::uint64_t last{};
        tx::ProgressSink publish = [&](const tx::PreflightProgress& p)
        {
            if (!validProgress(p) || p.id_ != id || p.kind_ != kind || p.sequence_ <= last)
                return;
            last = p.sequence_;
            if (parent)
                parent->remote(p);
            if (options.preflight_progress_)
                options.preflight_progress_(p);
        };
        publish(*reservation);
        std::stop_source finished;
        ClientOptions watch = options;
        watch.stop_ = finished.get_token();
        auto observer =
            observe(asio::executor_arg, ex, watch, token, id, publish,
                    kind != "destination" && (!parent || options.protocol_ == Protocol::http));
        std::exception_ptr failure;
        tx::PreflightReport result;
        try
        {
            result = co_await operation(id);
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        finished.request_stop();
        co_await observer;
        if (failure || options.stop_.stop_requested())
        {
            // The data connection has already stopped. Give cancellation its own bounded request.
            std::stop_source cleanup;
            watch.stop_ = cleanup.get_token();
            asio::steady_timer deadline(ex, std::chrono::seconds(4));
            deadline.async_wait(
                [cleanup](boost::system::error_code ec) mutable
                {
                    if (!ec)
                        cleanup.request_stop();
                });
            bool confirmed = false;
            try
            {
                auto p = co_await control(watch, token, "cancel", id);
                for (unsigned n = 0; p && !p->terminal() && n < 10 && !cleanup.stop_requested();
                     ++n)
                {
                    asio::steady_timer wait(ex, 100ms);
                    co_await wait.async_wait(cobalt::use_op);
                    p = co_await control(watch, token, "status", id);
                }
                if (p && validProgress(*p) && p->id_ == id && p->kind_ == kind)
                {
                    publish(*p);
                    confirmed = p->terminal() && !p->remote_unconfirmed_;
                }
            }
            catch (const std::exception&)
            {
            }
            if (!confirmed)
            {
                if (parent)
                    parent->unconfirmed();
                if (options.preflight_progress_)
                {
                    reservation->sequence_ = last + 1;
                    reservation->state_ = "CANCELLING";
                    reservation->remote_unconfirmed_ = true;
                    options.preflight_progress_(*reservation);
                }
            }
            if (failure)
                std::rethrow_exception(failure);
            throw std::runtime_error("Preflight cancelled");
        }
        co_return result;
    }
} // namespace netdisk::client
