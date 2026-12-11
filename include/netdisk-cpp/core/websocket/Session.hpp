#pragma once
#include "netdisk-cpp/core/SocketTypes.hpp"
#include <functional>

#include <boost/beast/websocket.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::core::websocket
{
    using Socket = boost::beast::websocket::stream<SSLSocketType>;
    using Handler = std::function<boost::cobalt::task<void>(Socket&, std::int64_t)>;
    auto accept(SSLSocketType stream,
                const boost::beast::http::request<boost::beast::http::empty_body>& request,
                const Handler& handler, std::int64_t owner) -> boost::cobalt::task<void>;
} // namespace netdisk::core::websocket
