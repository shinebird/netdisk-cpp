#pragma once

#include "netdisk-cpp/controller/http/Macros.hpp"
#include "netdisk-cpp/core/http/Types.hpp"

namespace netdisk::controller::http::response
{
    auto fileListing() -> core::http::ResponseHandler;
    NETDISK_CONTROLLER_RESPONSE(fileSearch);
    NETDISK_CONTROLLER_RESPONSE(fileInfo);
} // namespace netdisk::controller::http::response
