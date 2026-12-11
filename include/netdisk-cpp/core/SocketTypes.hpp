#pragma once
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::core
{
    using ExecutorType = boost::cobalt::use_op_t::executor_with_default<boost::cobalt::executor>;
    using SocketType = boost::asio::ip::tcp::socket::rebind_executor<ExecutorType>::other;
    using SSLSocketType = boost::asio::ssl::stream<SocketType>;
    using AcceptorType = boost::asio::ip::tcp::acceptor::rebind_executor<ExecutorType>::other;
} // namespace netdisk::core
