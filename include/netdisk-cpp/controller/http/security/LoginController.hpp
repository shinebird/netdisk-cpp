#pragma once

#include "netdisk-cpp/controller/http/Macros.hpp"

namespace netdisk::controller::http::security
{
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(login);
        NETDISK_CONTROLLER_REQUEST(logout);
    } // namespace request

    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(login);
        NETDISK_CONTROLLER_RESPONSE(logout);
    } // namespace response
} // namespace netdisk::controller::http::security
