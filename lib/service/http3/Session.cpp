#include "Session.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/service/http3/DownloadClient.hpp"

#include <chrono>
#include <exception>
#include <stop_token>
#include <vector>

#include <boost/asio/ip/udp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;

    // No waiter owns the handshake. Cancelling one waiter must not cancel its peers.
    struct Session::Flight
    {
            std::stop_source stop_;
            bool done_{};
            std::exception_ptr error_;
            std::vector<std::shared_ptr<asio::steady_timer>> waiters_;

            void finish(std::exception_ptr error)
            {
                error_ = error;
                done_ = true;
                for (auto& waiter : waiters_)
                    waiter->cancel();
            }

            auto wait(std::stop_token stop) -> cobalt::task<void>
            {
                if (!done_)
                {
                    const auto ex = co_await cobalt::this_coro::executor;
                    auto waiter = std::make_shared<asio::steady_timer>(
                        ex, asio::steady_timer::time_point::max());
                    waiters_.push_back(waiter);
                    boost::scope::scope_exit remove(
                        [&]
                        {
                            std::erase(waiters_, waiter);
                            if (!done_ && waiters_.empty())
                                stop_.request_stop();
                        });
                    std::stop_callback cancel(stop, [ex, waiter]
                                              { asio::post(ex, [waiter] { waiter->cancel(); }); });
                    if (!stop.stop_requested())
                        co_await cobalt::as_tuple(waiter->async_wait(cobalt::use_op));
                }
                if (stop.stop_requested() || !done_)
                    throw boost::system::system_error(asio::error::operation_aborted);
                if (error_)
                    std::rethrow_exception(error_);
            }
    };

    Session::~Session()
    {
        if (conn_)
            conn_->close();
        if (draining_)
            draining_->close();
    }

    auto Session::probe(client::ClientOptions options, std::string token, bool upload)
        -> cobalt::task<void>
    {
        options.stop_ = discovery_->stop_.get_token();
        if (upload)
            discovered_ = co_await probeUploadPort(options, token, *this);
        else
            discovered_ = co_await discoverPort(options, token);
    }

    auto Session::discover(const client::ClientOptions& options, const std::string& token,
                           bool upload) -> cobalt::task<Port>
    {
        if (options.stop_.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
        auto flight = discovery_;
        if (!flight)
        {
            flight = discovery_ = std::make_shared<Flight>();
            const auto ex = co_await cobalt::this_coro::executor;
            cobalt::spawn(ex, probe(options, token, upload),
                          [self = shared_from_this(), flight](std::exception_ptr error)
                          {
                              if (error)
                                  self->discovery_.reset();
                              flight->finish(error);
                          });
        }
        co_await flight->wait(options.stop_);
        co_return discovered_;
    }

    auto Session::connect(client::ClientOptions options, std::uint16_t port) -> cobalt::task<void>
    {
        const auto ex = co_await cobalt::this_coro::executor;
        const auto stop = connecting_->stop_.get_token();
        const auto origin = boost::urls::parse_uri(options.server_).value();
        const std::string host(origin.host_address());
        const std::string port_str = std::to_string(port);
        auto resolver = std::make_shared<asio::ip::udp::resolver>(ex);
        std::stop_callback cancel(stop, [resolver, ex]
                                  { asio::post(ex, [resolver] { resolver->cancel(); }); });
        if (stop.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
        auto results = co_await resolver->async_resolve(host, port_str, cobalt::use_op);
        if (results.empty())
            throw core::http3::Failure(core::http3::FailureKind::unavailable, "No HTTP/3 endpoint");
        core::http3::ClientTlsOptions tls;
        tls.verify_peer_ = true;
        tls.trust_ = options.trust_;
        conn_ = co_await core::http3::ClientSession::connect(
            ex, results.begin()->endpoint(), host, tls, std::chrono::seconds(10), stop,
            options.http3_max_packet_, options.http3_uso_);
        port_ = port;
    }

    auto Session::reusable() const noexcept -> bool { return conn_ && conn_->canAcceptNewStream(); }

    auto Session::ensureConnected(const client::ClientOptions& options, std::uint16_t port)
        -> cobalt::task<Connection>
    {
        if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
            throw std::invalid_argument("HTTP/3 does not support outbound TCP proxies");
        for (;;)
        {
            if (options.stop_.stop_requested())
                throw boost::system::system_error(asio::error::operation_aborted);
            if (conn_ && port == port_ && conn_->accepting())
            {
                if (conn_->canAcceptNewStream())
                    co_return conn_;
                auto pending = conn_;
                co_await pending->waitForStreamCredit(options.stop_);
                continue;
            }
            if (conn_ && !conn_->isAlive())
                conn_.reset();
            if (conn_)
            {
                if (draining_ && draining_->isAlive())
                {
                    auto older = draining_;
                    co_await older->waitForDrain(options.stop_);
                    continue;
                }
                draining_ = std::move(conn_);
                draining_->retire();
            }
            auto flight = connecting_;
            if (!flight)
            {
                flight = connecting_ = std::make_shared<Flight>();
                const auto ex = co_await cobalt::this_coro::executor;
                cobalt::spawn(ex, connect(options, port),
                              [self = shared_from_this(), flight](std::exception_ptr error)
                              {
                                  self->connecting_.reset();
                                  flight->finish(error);
                              });
            }
            co_await flight->wait(options.stop_);
        }
    }

    void Session::invalidate(const Connection& failed) noexcept
    {
        // A retained shared_ptr identifies the exact generation even after replacement.
        if (failed && failed == conn_ && !failed->isAlive())
            conn_.reset();
    }
} // namespace netdisk::service::http3
