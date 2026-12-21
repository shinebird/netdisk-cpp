#pragma once

#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/core/websocket/Session.hpp"
#include "netdisk-cpp/utils/url/Matches.hpp"

#include <stop_token>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/beast.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::core::http
{
    class Connection;
    class Config;

    using core::AcceptorType;
    using core::ExecutorType;
    using core::SocketType;
    using core::SSLSocketType;
    using WebsocketType = core::websocket::Socket;
    using RequestHandler = std::function<boost::cobalt::task<Request>(
        boost::beast::http::request_parser<boost::beast::http::empty_body>&, SSLSocketType&,
        boost::beast::flat_buffer&, const boost::urls::matches&, Config&, std::uint64_t,
        std::any&)>;
    using ResponseHandler = std::function<boost::cobalt::task<void>(
        Connection&, const boost::urls::matches&, Config&, std::uint64_t, std::any&)>;

    using AuthorizationHandler =
        std::function<bool(RequestView&, Config&, std::int64_t&, std::stop_token*)>;
} // namespace netdisk::core::http
