#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

#include <boost/asio/ip/udp.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    struct DownloadSession
    {
            std::shared_ptr<core::http3::ClientSession> conn_;
            std::uint16_t port_{0};
            std::size_t max_packet_{1452UZ};

            DownloadSession() = default;
            ~DownloadSession() { reset(); }
            DownloadSession(const DownloadSession&) = delete;
            auto operator=(const DownloadSession&) -> DownloadSession& = delete;

            auto ensureConnected(const client::ClientOptions& options, std::uint16_t port)
                -> boost::cobalt::task<std::shared_ptr<core::http3::ClientSession>>
            {
                if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
                    throw std::invalid_argument("HTTP/3 does not support outbound TCP proxies");
                if (conn_ && port_ == port && max_packet_ == options.http3_max_packet_ &&
                    conn_->canAcceptNewStream())
                    co_return conn_;
                if (conn_)
                {
                    conn_->close();
                    conn_.reset();
                }
                const auto ex = co_await boost::cobalt::this_coro::executor;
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
                    options.stop_, options.http3_max_packet_);
                port_ = port;
                max_packet_ = options.http3_max_packet_;
                co_return conn_;
            }

            auto reset() noexcept -> void
            {
                if (conn_)
                {
                    conn_->close();
                    conn_.reset();
                }
                port_ = 0;
            }
    };
} // namespace netdisk::service::http3
