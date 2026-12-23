#include "netdisk-cpp/service/websocket/Client.hpp"

#include <stdexcept>
#include <string>

#include <boost/asio/as_tuple.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/json.hpp>

namespace netdisk::utils::ssl
{
    template <class Handler>
    void async_teardown(boost::beast::role_type role, ClientSocket& socket, Handler&& handler)
    {
        boost::beast::websocket::async_teardown(role,
                                                static_cast<boost::asio::ip::tcp::socket&>(socket),
                                                std::forward<Handler>(handler));
    }
} // namespace netdisk::utils::ssl
namespace netdisk::service::websocket
{
    namespace beast = boost::beast;
    namespace ws = beast::websocket;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;

    struct Client::Impl
    {
            ws::stream<utils::ssl::ClientTLS::Stream&> socket_;
            explicit Impl(utils::ssl::ClientTLS::Stream& stream) : socket_(stream) {}
    };

    Client::Client(utils::ssl::ClientTLS::Stream& stream, std::size_t limit)
        : impl_(std::make_unique<Impl>(stream))
    {
        impl_->socket_.read_message_max(limit);
    }
    Client::~Client() = default;

    auto Client::open(std::string_view host, std::string_view target, std::string_view username,
                      std::string_view token) -> cobalt::task<void>
    {
        auto& socket = impl_->socket_;
        socket.set_option(ws::stream_base::decorator(
            [name = std::string(username), key = std::string(token)](ws::request_type& request)
            {
                request.set("username", name);
                request.set("Token", key);
            }));
        ws::response_type response;
        auto [ec] = co_await socket.async_handshake(response, host, target,
                                                    boost::asio::as_tuple(cobalt::use_op));
        if (ec == ws::error::upgrade_declined)
        {
            switch (response.result_int())
            {
            case 200:
            case 400:
            case 404:
            case 405:
            case 426:
            case 501:
                throw UpgradeUnavailable("WebSocket upgrade unavailable");
            case 401:
            case 403:
                throw std::runtime_error("WebSocket authorization denied");
            default:
                break;
            }
        }
        if (ec)
            throw boost::system::system_error(ec);
        socket.text(true);
    }

    auto Client::send(const json::value& command) -> cobalt::task<void>
    {
        auto data = json::serialize(command);
        co_await impl_->socket_.async_write(boost::asio::buffer(data), cobalt::use_op);
    }

    auto Client::receive() -> cobalt::task<json::value>
    {
        beast::flat_buffer buffer;
        auto& socket = impl_->socket_;
        const auto [ec, size] =
            co_await socket.async_read(buffer, boost::asio::as_tuple(cobalt::use_op));
        if (ec == ws::error::closed)
        {
            const auto code = socket.reason().code;
            if (code == ws::close_code::try_again_later)
                throw UpgradeUnavailable("WebSocket subscription limit reached");
            if (code != ws::close_code::normal && code != ws::close_code::going_away &&
                code != ws::close_code::none)
                throw std::runtime_error("WebSocket peer closed with an error");
        }
        if (ec)
            throw boost::system::system_error(ec);
        if (!impl_->socket_.got_text())
            throw std::runtime_error("Expected a WebSocket text message");
        co_return json::parse(beast::buffers_to_string(buffer.data()));
    }

    auto Client::close() -> cobalt::task<void>
    {
        co_await impl_->socket_.async_close(ws::close_code::normal, cobalt::use_op);
    }
} // namespace netdisk::service::websocket
