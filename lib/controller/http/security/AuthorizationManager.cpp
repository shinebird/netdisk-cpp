#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"

#include <boost/url.hpp>

#include <openssl/rand.h>

namespace netdisk::controller::http::security
{
    AuthorizationManager::AuthorizationManager()
    {
        ticket_key_.resize(32);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(ticket_key_.data()), 32) != 1)
        {
            throw std::runtime_error("Unable to generate WebSocket signing key");
        }
        for (auto& item : authorization_routers_)
        {
            item = std::make_unique<boost::urls::router<AuthorizationHandler>>();
        }
    }

    auto AuthorizationManager::addAuthorizationHandler(boost::beast::http::verb method,
                                                       std::string_view pattern,
                                                       AuthorizationHandler&& handler) -> void
    {
        this->authorization_routers_[static_cast<std::size_t>(method)]->insert(pattern,
                                                                               std::move(handler));
    }

    [[nodiscard]] auto
    AuthorizationManager::authorize(boost::beast::http::verb method, std::string_view target,
                                    const controller::security::Principal& user) const -> bool
    {
        boost::urls::matches url_match;
        boost::urls::url url = *boost::urls::parse_relative_ref(target);
        if (const auto* handler = authorization_routers_[static_cast<std::size_t>(method)]->find(
                url.remove_query().encoded_segments(), url_match))
        {
            return user.id_ != data::User::invalid_id_ && (*handler)(user, url_match);
        }
        // 默认放行
        return true;
    }
} // namespace netdisk::controller::http::security
