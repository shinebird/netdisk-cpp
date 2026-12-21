#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"

#include <charconv>

#include <boost/url.hpp>

#include <jwt-cpp/traits/boost-json/defaults.h>

namespace netdisk::controller::http::security
{
    namespace
    {
        auto ticketOwner(core::http::Config& config, std::string_view cookies,
                         std::string_view authority, std::string_view prefix = "netdisk_ws=",
                         const std::string& issuer = "netdisk-websocket")
            -> std::optional<std::int64_t>
        {
            std::optional<std::int64_t> result;
            while (!cookies.empty())
            {
                const auto next = cookies.find(';');
                auto item = cookies.substr(0, next);
                while (item.starts_with(' '))
                    item.remove_prefix(1);
                if (item.starts_with(prefix))
                {
                    if (result)
                        return {};
                    std::error_code ec;
                    try
                    {
                        const auto decoded = ::jwt::decode(std::string(item.substr(prefix.size())));
                        ::jwt::verify()
                            .allow_algorithm(::jwt::algorithm::hs256{
                                config.getAuthorizationManager()->ticketKey()})
                            .with_issuer(issuer)
                            .with_audience(std::string(authority))
                            .verify(decoded, ec);
                        if (ec || !decoded.has_expires_at() || !decoded.has_subject())
                            return {};
                        const auto subject = decoded.get_subject();
                        std::int64_t id{};
                        const auto [end, error] =
                            std::from_chars(subject.data(), subject.data() + subject.size(), id);
                        if (error != std::errc{} || end != subject.data() + subject.size())
                            return {};
                        result = id;
                        if (prefix == "netdisk_ws=")
                            return id;
                    }
                    catch (const std::exception&)
                    {
                        return {};
                    }
                }
                if (next == cookies.npos)
                    break;
                cookies.remove_prefix(next + 1);
            }
            return result;
        }
        auto archivePrefix(std::string_view id) -> std::string
        {
            return "__Secure-netdisk_archive_" + std::string(id) + "=";
        }
    } // namespace

    auto archiveId(std::string_view target) -> std::string_view
    {
        if (!target.starts_with(archive_save))
            return {};
        target.remove_prefix(archive_save.size());
        if (!target.starts_with("?id="))
            return {};
        target.remove_prefix(4);
        if (target.size() != 32 || target.find_first_not_of("0123456789abcdef") != target.npos)
            return {};
        return target;
    }

    auto archiveCookie(core::http::Config& config, std::int64_t owner, std::string_view authority,
                       std::string_view id, bool clear) -> std::string
    {
        const auto lifetime = service::http::ArchiveTickets::lifetime;
        auto value = archivePrefix(id);
        if (!clear)
            value +=
                ::jwt::create()
                    .set_subject(std::to_string(owner))
                    .set_issuer("netdisk-archive")
                    .set_audience(std::string(authority) + "/" + std::string(id))
                    .set_expires_in(lifetime)
                    .sign(::jwt::algorithm::hs256{config.getAuthorizationManager()->ticketKey()});
        return value + "; Secure; HttpOnly; SameSite=Strict; Path=" + std::string(archive_save) +
               "; Max-Age=" + std::to_string(clear ? 0 : lifetime.count());
    }

    auto issueWebsocketTicket(core::http::Config& config, std::int64_t owner,
                              std::string_view authority) -> std::string
    {
        return ::jwt::create()
            .set_subject(std::to_string(owner))
            .set_issuer("netdisk-websocket")
            .set_audience(std::string(authority))
            .set_expires_in(std::chrono::minutes(1))
            .sign(::jwt::algorithm::hs256{config.getAuthorizationManager()->ticketKey()});
    }

    auto verifyUserToken(core::http::RequestView& request, core::http::Config& config,
                         std::int64_t& owner) -> bool
    {
        auto target = request->target();
        if (request->method() == boost::beast::http::verb::post && target.starts_with(archive_save))
        {
            const auto id = archiveId(target);
            const auto host = request->operator[]("Host");
            if (id.empty() || host.empty() ||
                !boost::beast::iequals(request->operator[]("Origin"),
                                       "https://" + std::string(host)))
                return false;
            const auto subject = ticketOwner(config, request->operator[]("Cookie"),
                                             std::string(host) + "/" + std::string(id),
                                             archivePrefix(id), "netdisk-archive");
            if (!subject)
                return false;
            owner = *subject;
            return true;
        }
        controller::security::Principal user;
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
            if (const auto id = origin.empty()
                                    ? std::nullopt
                                    : ticketOwner(config, request->operator[]("Cookie"), host))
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
        auto authenticated =
            config.getUserAuthenticator()->authenticate(std::string(token), user_name);
        if (!authenticated ||
            !config.getAuthorizationManager()->authorize(request->method(), target, *authenticated))
            return false;
        owner = authenticated->id_;
        return true;
    }
} // namespace netdisk::controller::http::security
