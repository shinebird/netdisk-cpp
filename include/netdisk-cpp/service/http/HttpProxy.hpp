#pragma once
#include <string>

#include <boost/asio/ip/tcp.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::http
{
    auto connectTunnel(boost::asio::ip::tcp::socket& socket, const std::string& target)
        -> boost::cobalt::task<void>;
}
