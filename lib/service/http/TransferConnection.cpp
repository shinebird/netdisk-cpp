#include "TransferConnection.hpp"

#include <array>
#include <charconv>
#include <vector>

#include <boost/asio/connect.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace cobalt = boost::cobalt;
    namespace
    {
        using Bytes = std::vector<std::uint8_t>;

        void appendString(Bytes& bytes, const std::string& value)
        {
            if (value.empty() || value.size() > 255)
                throw ProxyError("Invalid SOCKS5 string length");
            bytes.push_back(static_cast<std::uint8_t>(value.size()));
            bytes.insert(bytes.end(), value.begin(), value.end());
        }

        auto connectSocks5(asio::ip::tcp::socket& socket, const TransferProxy& proxy,
                           const std::string& host, const std::string& port) -> cobalt::task<void>
        {
            std::uint16_t number{};
            const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), number);
            if (ec != std::errc{} || end != port.data() + port.size() || !number)
                throw ProxyError("Invalid SOCKS5 target port");
            const std::uint8_t method = proxy.username_.empty() ? 0 : 2;
            const std::array<std::uint8_t, 3> greeting{5, 1, method};
            co_await asio::async_write(socket, asio::buffer(greeting), cobalt::use_op);
            std::array<std::uint8_t, 2> reply{};
            co_await asio::async_read(socket, asio::buffer(reply), cobalt::use_op);
            if (reply[0] != 5 || reply[1] != method)
                throw ProxyError("SOCKS5 authentication method rejected");
            if (method == 2)
            {
                Bytes credentials{1};
                appendString(credentials, proxy.username_);
                appendString(credentials, proxy.password_);
                co_await asio::async_write(socket, asio::buffer(credentials), cobalt::use_op);
                co_await asio::async_read(socket, asio::buffer(reply), cobalt::use_op);
                if (reply[0] != 1 || reply[1] != 0)
                    throw ProxyError("SOCKS5 authentication failed");
            }

            Bytes command{5, 1, 0};
            boost::system::error_code address_error;
            const auto address = asio::ip::make_address(host, address_error);
            if (address_error)
            {
                command.push_back(3);
                appendString(command, host);
            }
            else if (address.is_v4())
            {
                command.push_back(1);
                auto bytes = address.to_v4().to_bytes();
                command.insert(command.end(), bytes.begin(), bytes.end());
            }
            else
            {
                command.push_back(4);
                auto bytes = address.to_v6().to_bytes();
                command.insert(command.end(), bytes.begin(), bytes.end());
            }
            command.push_back(static_cast<std::uint8_t>(number >> 8));
            command.push_back(static_cast<std::uint8_t>(number));
            co_await asio::async_write(socket, asio::buffer(command), cobalt::use_op);
            std::array<std::uint8_t, 4> header{};
            co_await asio::async_read(socket, asio::buffer(header), cobalt::use_op);
            if (header[0] != 5 || header[2] != 0)
                throw ProxyError("Invalid SOCKS5 response");
            if (header[1] != 0)
                throw ProxyError("SOCKS5 CONNECT rejected (code " + std::to_string(header[1]) +
                                 ")");
            std::size_t length{};
            switch (header[3])
            {
            case 1:
                length = 4;
                break;
            case 4:
                length = 16;
                break;
            case 3:
                co_await asio::async_read(socket, asio::buffer(reply.data(), 1), cobalt::use_op);
                length = reply[0];
                if (!length)
                    throw ProxyError("Empty SOCKS5 bound address");
                break;
            default:
                throw ProxyError("Invalid SOCKS5 address type");
            }
            std::array<std::uint8_t, 257> bound{};
            co_await asio::async_read(socket, asio::buffer(bound.data(), length + 2),
                                      cobalt::use_op);
        }
    } // namespace
    TransferConnection::TransferConnection(const cobalt::executor& executor, TLS& tls,
                                           boost::urls::authority_view authority,
                                           std::stop_token stop, std::size_t tls_output_size)
        : authority_(authority), resolver_(std::make_shared<tcp::resolver>(executor)),
          socket_(std::make_shared<TLS::Stream>(
              tls.makeStream(tcp::socket(executor), authority_.host_address(), tls_output_size))),
          stop_(stop), cancel_(stop,
                               [executor, resolver = resolver_, socket = socket_]
                               {
                                   asio::post(executor,
                                              [resolver, socket]
                                              {
                                                  resolver->cancel();
                                                  boost::system::error_code ignored;
                                                  socket->next_layer().cancel(ignored);
                                                  socket->next_layer().shutdown(
                                                      tcp::socket::shutdown_both, ignored);
                                              });
                               })
    {
    }
    auto TransferConnection::connect(bool tls, const TransferProxy& proxy) -> cobalt::task<void>
    {
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        auto host = authority_.host_address();
        std::string port =
            authority_.has_port() ? std::string(authority_.port()) : (tls ? "443" : "80");
        tcp::resolver::results_type endpoints;
        auto resolve =
            asio::async_initiate<decltype(cobalt::use_op), void(boost::system::error_code)>(
                [&](auto complete)
                {
                    resolver_->async_resolve(proxy.type_ == ProxyType::direct ? host : proxy.host_,
                                             proxy.type_ == ProxyType::direct ? port : proxy.port_,
                                             [&, complete = std::move(complete)](
                                                 boost::system::error_code ec,
                                                 tcp::resolver::results_type result) mutable
                                             {
                                                 endpoints = std::move(result);
                                                 std::move(complete)(ec);
                                             });
                },
                cobalt::use_op);
        co_await resolve;
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        co_await asio::async_connect(socket_->next_layer(), endpoints, cobalt::use_op);
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        if (proxy.type_ == ProxyType::socks5)
            co_await connectSocks5(socket_->next_layer(), proxy, host, port);
        else if (tls && proxy.type_ == ProxyType::http)
        {
            auto target = std::string(authority_.encoded_host()) + ":" + port;
            http::request<http::empty_body> request(http::verb::connect, target, 11);
            request.set(http::field::host, target);
            co_await http::async_write(socket_->next_layer(), request, cobalt::use_op);
            beast::flat_buffer buffer;
            http::response_parser<http::empty_body> response;
            response.skip(true);
            co_await http::async_read_header(socket_->next_layer(), buffer, response,
                                             cobalt::use_op);
            if (response.get().result_int() / 100 != 2)
                throw std::runtime_error("Proxy rejected CONNECT");
        }
        if (tls)
            co_await socket_->async_handshake(asio::ssl::stream_base::client, cobalt::use_op);
    }
} // namespace netdisk::service::http
