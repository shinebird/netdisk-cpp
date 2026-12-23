#pragma once
#include "netdisk-cpp/service/generic/network/tcp/OutboundOptions.hpp"

namespace netdisk::service::http
{
    using TransferProxy = generic::network::tcp::OutboundOptions;
    using generic::network::tcp::ProxyError;
    using generic::network::tcp::ProxyType;
} // namespace netdisk::service::http
