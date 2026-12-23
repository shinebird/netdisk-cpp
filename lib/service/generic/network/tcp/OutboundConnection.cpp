#include "netdisk-cpp/service/generic/network/tcp/OutboundConnection.hpp"

#include <array>
#include <charconv>
#include <vector>

#include <boost/asio/connect.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::generic::network::tcp
{
    namespace asio = boost::asio;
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

        auto connectSocks5(asio::ip::tcp::socket& socket, const OutboundOptions& proxy,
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
    auto connectOutbound(asio::ip::tcp::socket& socket, asio::ip::tcp::resolver& resolver,
                         const std::string& host, const std::string& port,
                         const OutboundOptions& proxy, std::stop_token stop) -> cobalt::task<void>
    {
        using tcp = asio::ip::tcp;
        if (stop.stop_requested())
            throw std::runtime_error("Stopped");
        tcp::resolver::results_type endpoints;
        auto resolve =
            asio::async_initiate<decltype(cobalt::use_op), void(boost::system::error_code)>(
                [&](auto complete)
                {
                    resolver.async_resolve(proxy.type_ == ProxyType::direct ? host : proxy.host_,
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
        if (stop.stop_requested())
            throw std::runtime_error("Stopped");
        co_await asio::async_connect(socket, endpoints, cobalt::use_op);
        if (stop.stop_requested())
            throw std::runtime_error("Stopped");
        if (proxy.type_ == ProxyType::socks5)
            co_await connectSocks5(socket, proxy, host, port);
    }
} // namespace netdisk::service::generic::network::tcp
