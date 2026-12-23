#include "netdisk-cpp/service/http/HttpProxy.hpp"
#include "netdisk-cpp/service/http/TransferProxy.hpp"

#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::http
{
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace cobalt = boost::cobalt;
    auto connectTunnel(boost::asio::ip::tcp::socket& socket, const std::string& target)
        -> cobalt::task<void>
    {
        http::request<http::empty_body> request(http::verb::connect, target, 11);
        request.set(http::field::host, target);
        co_await http::async_write(socket, request, cobalt::use_op);
        beast::flat_buffer buffer;
        http::response_parser<http::empty_body> response;
        response.skip(true);
        co_await http::async_read_header(socket, buffer, response, cobalt::use_op);
        if (response.get().result_int() / 100 != 2)
            throw ProxyError(response.get().result_int() == 407 ? "PROXY_AUTH_FAILED"
                                                                : "PROXY_REJECTED");
        if (buffer.size())
            throw ProxyError("PROXY_PROTOCOL_ERROR");
    }
} // namespace netdisk::service::http
