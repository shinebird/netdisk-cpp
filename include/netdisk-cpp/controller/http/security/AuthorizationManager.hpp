#pragma once

#include "netdisk-cpp/controller/generic/security/Authentication.hpp"
#include "netdisk-cpp/utils/url/Matches.hpp"
#include "netdisk-cpp/utils/url/Router.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>

#include <boost/beast/http/verb.hpp>

namespace netdisk::controller::http::security
{
    using AuthorizationHandler =
        std::function<bool(const controller::security::Principal&, const boost::urls::matches&)>;

    class AuthorizationManager
    {
        public:
            AuthorizationManager();
            [[nodiscard]] auto ticketKey() const -> const std::string& { return ticket_key_; }
            auto addAuthorizationHandler(boost::beast::http::verb method, std::string_view pattern,
                                         AuthorizationHandler&& handler) -> void;
            [[nodiscard]] auto authorize(boost::beast::http::verb method, std::string_view target,
                                         const controller::security::Principal& user) const -> bool;

        private:
            std::string ticket_key_;
            std::array<std::unique_ptr<boost::urls::router<AuthorizationHandler>>,
                       std::to_underlying(boost::beast::http::verb::unlink) + 1>
                authorization_routers_;
    };
} // namespace netdisk::controller::http::security
