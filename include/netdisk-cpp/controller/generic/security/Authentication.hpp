#pragma once

#include "netdisk-cpp/data/User.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace netdisk::controller::security
{
    struct Principal
    {
            std::int64_t id_ = data::User::invalid_id_;
            std::string username_;
            data::User::Auth auth_{};
    };

    class Authentication
    {
        public:
            virtual ~Authentication() = default;
            virtual auto authenticate(const std::string& token,
                                      std::optional<std::string_view> username = {})
                -> std::optional<Principal> = 0;
    };
} // namespace netdisk::controller::security
