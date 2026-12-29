#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

#include <boost/asio/ip/udp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    struct DownloadSession
    {
            std::shared_ptr<core::http3::ClientSession> conn_;
            std::uint16_t port_{0};
            std::size_t max_packet_{1452UZ};
            std::string uso_mode_{"auto"};
            bool connecting_{false};
            std::vector<std::shared_ptr<boost::asio::steady_timer>> waiters_;

            DownloadSession() = default;
            ~DownloadSession() { reset(); }
            DownloadSession(const DownloadSession&) = delete;
            auto operator=(const DownloadSession&) -> DownloadSession& = delete;

            auto ensureConnected(const client::ClientOptions& options, std::uint16_t port)
                -> boost::cobalt::task<std::shared_ptr<core::http3::ClientSession>>
            {
                if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
                    throw std::invalid_argument("HTTP/3 does not support outbound TCP proxies");
                const auto ex = co_await boost::cobalt::this_coro::executor;
                while (connecting_)
                {
                    auto waiter = std::make_shared<boost::asio::steady_timer>(ex);
                    waiter->expires_at(boost::asio::steady_timer::time_point::max());
                    waiters_.push_back(waiter);
                    std::stop_callback stop_cb(options.stop_, [waiter] { waiter->cancel(); });
                    boost::system::error_code ignored;
                    co_await waiter->async_wait(
                        boost::asio::redirect_error(boost::cobalt::use_op, ignored));
                    if (options.stop_.stop_requested())
                        throw boost::system::system_error(boost::asio::error::operation_aborted);
                }
                if (conn_ && port_ == port && max_packet_ == options.http3_max_packet_ &&
                    uso_mode_ == options.http3_uso_ && conn_->canAcceptNewStream())
                    co_return conn_;
                if (conn_)
                {
                    conn_->close();
                    conn_.reset();
                }
                connecting_ = true;
                const boost::scope::scope_exit wake_waiters(
                    [this] noexcept
                    {
                        connecting_ = false;
                        auto local = std::move(waiters_);
                        waiters_.clear();
                        for (auto& waiter : local)
                            waiter->cancel();
                    });
                const auto origin = boost::urls::parse_uri(options.server_).value();
                const std::string host(origin.host_address());
                const std::string port_str = std::to_string(port);
                boost::asio::ip::udp::resolver resolver(ex);
                auto results =
                    co_await resolver.async_resolve(host, port_str, boost::cobalt::use_op);
                if (results.empty())
                    throw std::runtime_error("Failed to resolve HTTP/3 endpoint");
                core::http3::ClientTlsOptions tls_opts;
                tls_opts.verify_peer_ = true;
                tls_opts.trust_ = options.trust_;
                conn_ = co_await core::http3::ClientSession::connect(
                    ex, results.begin()->endpoint(), host, tls_opts, std::chrono::seconds(10),
                    options.stop_, options.http3_max_packet_, options.http3_uso_);
                port_ = port;
                max_packet_ = options.http3_max_packet_;
                uso_mode_ = options.http3_uso_;
                co_return conn_;
            }

            auto reset(const std::shared_ptr<core::http3::ClientSession>& failed = nullptr) noexcept
                -> void
            {
                if (failed && conn_ != failed)
                    return;
                if (conn_)
                {
                    conn_->close();
                    conn_.reset();
                }
                port_ = 0;
            }
    };
} // namespace netdisk::service::http3
