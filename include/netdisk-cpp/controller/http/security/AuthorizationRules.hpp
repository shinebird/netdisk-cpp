#pragma once

#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"

namespace netdisk::controller::http::security::authorization_rules
{
    auto serviceGet(const controller::security::Principal& user, const boost::urls::matches& match)
        -> bool;
    auto servicePost(const controller::security::Principal& user, const boost::urls::matches& match)
        -> bool;
} // namespace netdisk::controller::http::security::authorization_rules
