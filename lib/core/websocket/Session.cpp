#include "netdisk-cpp/core/websocket/Session.hpp"

#include <boost/asio/redirect_error.hpp>
#include <boost/beast/websocket/ssl.hpp>

namespace netdisk::core::websocket
{
    auto accept(SSLSocketType stream,
                const boost::beast::http::request<boost::beast::http::empty_body>& request,
                const Handler& handler, std::int64_t owner) -> boost::cobalt::task<void>
    {
        Socket socket(std::move(stream));
        socket.set_option(boost::beast::websocket::stream_base::timeout::suggested(
            boost::beast::role_type::server));
        boost::system::error_code error;
        co_await socket.async_accept(request,
                                     boost::asio::redirect_error(boost::cobalt::use_op, error));
        if (!error)
            co_await handler(socket, owner);
    }
} // namespace netdisk::core::websocket
