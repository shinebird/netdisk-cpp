#include "TransferConnection.hpp"
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"

#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    auto serverStatus(const client::ClientOptions& options, const std::string& token)
        -> boost::cobalt::task<runtime::ServerStatus>
    {
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;
        const auto ex = co_await cobalt::this_coro::executor;
        const auto origin = boost::urls::parse_uri(options.server_).value().authority();
        utils::ssl::ClientTLS tls(true, options.trust_);
        std::stop_source stop;
        std::stop_callback interrupt(options.stop_, [&] { stop.request_stop(); });
        boost::asio::steady_timer timer(ex, std::chrono::seconds(15));
        timer.async_wait(
            [s = stop](auto ec) mutable
            {
                if (!ec)
                    s.request_stop();
            });
        const auto pool_key = makePoolKey(origin, options.outbound_, options.trust_);
        wire::request<wire::empty_body> request(wire::verb::get, "/service/server/status", 11);
        request.set(wire::field::host, origin.buffer());
        request.set("username", options.username_);
        request.set("Token", token);
        request.keep_alive(true);
        for (bool retry = true;; retry = false)
        {
            auto pooled = core::http::ConnectionPool::take(ex, pool_key);
            const bool reused = pooled != nullptr;
            TransferConnection connection =
                reused ? TransferConnection(ex, std::move(pooled), origin, stop.get_token())
                       : TransferConnection(ex, tls, origin, stop.get_token());
            boost::beast::flat_buffer buffer;
            wire::response_parser<wire::string_body> parser;
            parser.body_limit(65536);
            try
            {
                if (!reused)
                    co_await connection.connect(true, options.outbound_);
                auto& socket = connection.stream();
                co_await wire::async_write(socket, request, cobalt::use_op);
                co_await wire::async_read(socket, buffer, parser, cobalt::use_op);
                const auto& reply = parser.get();
                if (reply.keep_alive() && !buffer.size() && !stop.stop_requested())
                    core::http::ConnectionPool::put(ex, pool_key, connection.releaseStream());
                if (reply.result() == wire::status::forbidden)
                    throw std::runtime_error("Administrator required");
                if (reply.result() == wire::status::not_found)
                    throw std::runtime_error("Server status unsupported");
                if (reply.result() != wire::status::ok)
                    throw std::runtime_error("Server status failed (HTTP " +
                                             std::to_string(reply.result_int()) + ")");
                co_return status_wire::decode(boost::json::parse(reply.body()).as_object());
            }
            catch (const boost::system::system_error& error)
            {
                if (retry && reused && !parser.got_some() && !buffer.size() &&
                    idleDisconnect(error.code()) && !stop.stop_requested())
                    continue;
                throw;
            }
        }
    }
} // namespace netdisk::service::http
