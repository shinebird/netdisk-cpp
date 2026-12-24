#pragma once

#include "netdisk-cpp/core/SocketTypes.hpp"

#include <chrono>
#include <functional>
#include <stop_token>
#include <string>

#include <boost/beast/websocket.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::core::websocket
{
    using Socket = boost::beast::websocket::stream<SSLSocketType>;
    struct Identity
    {
            std::int64_t owner_{};
            std::string browser_user_;
            std::chrono::system_clock::time_point expires_{};
            std::stop_token logout_;
            bool administrator_{};
    };
    using Handler = std::function<boost::cobalt::task<void>(Socket&, const Identity&)>;
    auto accept(Socket& socket,
                const boost::beast::http::request<boost::beast::http::empty_body>& request,
                const Handler& handler, const Identity& identity) -> boost::cobalt::task<void>;
} // namespace netdisk::core::websocket
