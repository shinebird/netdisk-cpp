#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/utils/jwt/JWT.hpp"

#include <boost/url.hpp>

#include <openssl/rand.h>

#include <charconv>

namespace netdisk::controller::http::security
{
    namespace
    {
        const auto& ticketKey()
        {
            static const auto key = []
            {
                std::string bytes(32, '\0');
                if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), 32) != 1)
                    throw std::runtime_error("Unable to generate WebSocket signing key");
                return bytes;
            }();
            return key;
        }

        auto ticketOwner(std::string_view cookies, std::string_view authority)
            -> std::optional<std::int64_t>
        {
            while (!cookies.empty())
            {
                const auto next = cookies.find(';');
                auto item = cookies.substr(0, next);
                while (item.starts_with(' '))
                    item.remove_prefix(1);
                if (item.starts_with("netdisk_ws="))
                {
                    std::error_code ec;
                    try
                    {
                        const auto decoded = ::jwt::decode(std::string(item.substr(11)));
                        ::jwt::verify()
                            .allow_algorithm(::jwt::algorithm::hs256{ticketKey()})
                            .with_issuer("netdisk-websocket")
                            .with_audience(std::string(authority))
                            .verify(decoded, ec);
                        if (ec || !decoded.has_expires_at() || !decoded.has_subject())
                            return {};
                        const auto subject = decoded.get_subject();
                        std::int64_t id{};
                        const auto [end, error] =
                            std::from_chars(subject.data(), subject.data() + subject.size(), id);
                        if (error == std::errc{} && end == subject.data() + subject.size())
                            return id;
                    }
                    catch (const std::exception&)
                    {
                        return {};
                    }
                    return {};
                }
                if (next == cookies.npos)
                    break;
                cookies.remove_prefix(next + 1);
            }
            return {};
        }
    } // namespace

    auto issueWebsocketTicket(std::int64_t owner, std::string_view authority) -> std::string
    {
        return ::jwt::create()
            .set_subject(std::to_string(owner))
            .set_issuer("netdisk-websocket")
            .set_audience(std::string(authority))
            .set_expires_in(std::chrono::minutes(1))
            .sign(::jwt::algorithm::hs256{ticketKey()});
    }

    auto verifyUserToken(core::http::RequestView& request, core::http::Config& config,
                         std::int64_t& owner) -> bool
    {
        auto target = request->target();
        repository::User user;
        if (config.getAuthorizationManager()->authorize(request->method(), target, user))
        {
            return true;
        }
        const bool websocket = target.starts_with("/webSocket/");
        if (websocket)
        {
            const auto host = request->operator[]("Host");
            const auto origin = request->operator[]("Origin");
            if (!origin.empty() && !boost::beast::iequals(origin, "https://" + std::string(host)))
                return false;
            if (const auto id = origin.empty() ? std::nullopt
                                               : ticketOwner(request->operator[]("Cookie"), host))
            {
                owner = *id;
                return true;
            }
        }
        auto user_name_header = request->operator[]("username");
        auto token_header = request->operator[]("Token");
        if (websocket && (user_name_header.empty() || token_header.empty()))
            return false;
        boost::urls::url_view url = target;
        auto user_name_url = url.params().get_or("username");
        auto token_url = url.params().get_or("token");
        auto user_name =
            !user_name_header.empty() ? user_name_header : boost::core::string_view(user_name_url);
        auto token = !token_header.empty() ? token_header : boost::core::string_view(token_url);
        if (config.getUserAuthenticator()->hasToken(user_name, token))
        {
            if (utils::jwt::verifyUserToken(user_name, token))
            {
                const auto authenticated = config.getUserAuthenticator()->getUser(user_name);
                if (!authenticated || !config.getAuthorizationManager()->authorize(
                                          request->method(), target, *authenticated))
                    return false;
                owner = authenticated->getId();
                return true;
            }
            config.getUserAuthenticator()->removeToken(user_name, token);
            return false;
        }
        return false;
    }
} // namespace netdisk::controller::http::security
