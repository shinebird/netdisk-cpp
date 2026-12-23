#pragma once
#include "netdisk-cpp/service/generic/network/tcp/OutboundOptions.hpp"

#include <stop_token>

#include <boost/asio/ip/tcp.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::generic::network::tcp
{
    auto connectOutbound(boost::asio::ip::tcp::socket& socket,
                         boost::asio::ip::tcp::resolver& resolver, const std::string& host,
                         const std::string& port, const OutboundOptions& proxy,
                         std::stop_token stop) -> boost::cobalt::task<void>;
}
