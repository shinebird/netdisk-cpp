#pragma once

#include "netdisk-cpp/core/http3/Server.hpp"

namespace netdisk::controller::http3
{
    void registerAll(core::http3::Server& server);
} // namespace netdisk::controller::http3
