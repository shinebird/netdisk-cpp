#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <optional>
#include <utility>

#include <boost/json.hpp>

namespace netdisk::controller::http::request
{
    NETDISK_CONTROLLER_REQUEST(browserArchive)
    {
        namespace wire = boost::beast::http;
        wire::request_parser<wire::string_body> body(std::move(parser));
        co_await wire::async_read(stream, buffer, body);
        auto& request = body.get();
        const auto host = request[wire::field::host];
        const bool prepare = request.target() == security::archive_prepare;
        const bool valid =
            request.count(wire::field::host) == 1 && !host.empty() &&
            request.count(wire::field::origin) == 1 &&
            boost::beast::iequals(request[wire::field::origin], "https://" + std::string(host)) &&
            !request.count(wire::field::range);
        if (valid && prepare && request.count("username") == 1 && request.count("Token") == 1 &&
            !request["username"].empty() && !request["Token"].empty() &&
            request.count(wire::field::content_type) == 1 &&
            boost::beast::iequals(request[wire::field::content_type], "application/json"))
            extra_data = std::move(request.body());
        else if (valid && !prepare && !security::archiveId(request.target()).empty() &&
                 request.count(wire::field::cookie) == 1 && !request.count("username") &&
                 !request.count("Token") && request.body().empty())
            extra_data = true;
        co_return pro::make_proxy<core::http::proxy::Request>(std::move(request));
    }
} // namespace netdisk::controller::http::request

namespace netdisk::controller::http::response
{
    namespace
    {
        namespace wire = boost::beast::http;
        namespace tx = service::transfer;
        namespace work = core::work;
        using Tickets = service::http::ArchiveTickets;
        auto parseArchive(const boost::json::value& body)
            -> std::optional<service::transfer::ArchiveRequest>
        {
            const auto* object = body.if_object();
            if (!object)
                return {};
            const auto* paths = object->if_contains("paths");
            if (!paths || !paths->is_array())
                return {};
            service::transfer::ArchiveRequest request;
            for (const auto& path : paths->as_array())
            {
                if (!path.is_string())
                    return {};
                request.paths_.emplace_back(path.as_string());
            }
            for (const auto& [key, value] : *object)
            {
                if (key == "paths")
                    continue;
                if (key == "method" && value.is_string())
                    request.method_ = value.as_string();
                else if (key == "codec" && value.is_string())
                    request.codec_ = value.as_string();
                else if (key == "level" && value.is_int64() && std::in_range<int>(value.as_int64()))
                    request.level_ = static_cast<int>(value.as_int64());
                else
                    return {};
            }
            return request;
        }
        auto decode(std::string_view body) -> std::optional<tx::ArchiveRequest>
        {
            boost::system::error_code ec;
            auto json = boost::json::parse(body, ec);
            return ec ? std::nullopt : parseArchive(json);
        }

        auto digest(std::string_view token) -> std::string
        {
            utils::Sha256 hash;
            hash.add(token);
            return hash.digest();
        }

        auto activeSession(const service::http::ArchiveTicket& ticket, core::http::Config& config)
            -> bool
        {
            auto& users = *config.getUserAuthenticator();
            if (const auto tokens = users.getTokens(ticket.username_))
            {
                for (const auto& token : *tokens)
                {
                    if (digest(token) != ticket.session_digest_)
                        continue;
                    const auto principal = users.authenticate(token, ticket.username_);
                    return principal && principal->id_ == ticket.owner_ &&
                           config.getAuthorizationManager()->authorize(
                               wire::verb::post, security::archive_save, *principal);
                }
            }
            return false;
        }

        auto prepareArchive(Tickets& tickets, core::http::Connection& connection,
                            core::http::Config& config, std::any& extra)
            -> boost::cobalt::task<void>
        {
            auto* body = std::any_cast<std::string>(&extra);
            if (!body)
                co_return co_await connection.errorReply(wire::status::bad_request,
                                                         "Invalid archive preparation", config);
            auto& workers = config.workers();
            auto stop = workers.stopToken();
            auto check = [&]
            {
                const auto request = decode(*body);
                if (!request)
                    return wire::status::bad_request;
                const auto plan = tx::prepareArchive(*request, stop);
                return plan ? wire::status::ok : service::http::archiveStatus(plan.error());
            };
            const auto status = co_await work::run(workers, work::WorkKind::file, check, stop);
            if (status != wire::status::ok)
                co_return co_await connection.errorReply(status, "Cannot prepare archive", config);
            auto& request = connection.getRequestProxy();
            const std::string authority(request->operator[]("Host"));
            const auto id =
                tickets.issue({connection.user_id_, std::string(request->operator[]("username")),
                               digest(request->operator[]("Token")), authority, std::move(*body)});
            if (!id)
                co_return co_await connection.errorReply(wire::status::too_many_requests,
                                                         "Too many pending archives", config);
            wire::fields fields;
            fields.set(wire::field::cache_control, "no-store");
            fields.set(wire::field::set_cookie,
                       security::archiveCookie(config, connection.user_id_, authority, *id, false));
            const auto reply = boost::json::serialize(boost::json::object{
                {"downloadId",                       *id},
                { "expiresIn", Tickets::lifetime.count()}
            });
            co_await connection.staticBodyReply(wire::status::ok, reply, reply.size(),
                                                "application/json", config, fields);
        }

        auto saveArchive(Tickets& tickets, core::http::Connection& connection,
                         core::http::Config& config, std::any& extra) -> boost::cobalt::task<void>
        {
            auto& request = connection.getRequestProxy();
            const auto id = security::archiveId(request->target());
            if (!std::any_cast<bool>(&extra) || id.empty())
                co_return co_await connection.errorReply(wire::status::bad_request,
                                                         "Invalid download request", config);
            const auto authority = request->operator[]("Host");
            const auto ticket = tickets.take(id, connection.user_id_, authority);
            if (!ticket)
                co_return co_await connection.errorReply(wire::status::gone,
                                                         "Download ticket expired", config);
            if (!activeSession(*ticket, config))
                co_return co_await connection.errorReply(wire::status::unauthorized,
                                                         "Login expired", config);
            auto parse = [&] { return decode(ticket->request_); };
            const auto selection = co_await work::run(config.workers(), work::WorkKind::file, parse,
                                                      config.workers().stopToken());
            if (!selection)
                co_return co_await connection.errorReply(wire::status::bad_request,
                                                         "Invalid archive request", config);
            // Recheck the original paths against the current filesystem, not the preflight plan.
            co_await service::http::downloadArchive(
                *selection, connection, config,
                security::archiveCookie(config, connection.user_id_, authority, id, true));
        }
    } // namespace

    auto browserArchive(std::shared_ptr<service::http::ArchiveTickets> tickets, bool prepare)
        -> core::http::ResponseHandler
    {
        return [tickets = std::move(tickets),
                prepare](core::http::Connection& connection, const boost::urls::matches&,
                         core::http::Config& config, std::uint64_t, std::any& extra)
        {
            return prepare ? prepareArchive(*tickets, connection, config, extra)
                           : saveArchive(*tickets, connection, config, extra);
        };
    }

    NETDISK_CONTROLLER_RESPONSE(downloadArchive)
    {
        auto request = parseArchive(std::any_cast<const boost::json::value&>(extra_data));
        if (!request ||
            !connection.getRequestProxy()->operator[](boost::beast::http::field::range).empty())
            co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                     "Invalid archive request", config);
        co_await service::http::downloadArchive(*request, connection, config);
    }
} // namespace netdisk::controller::http::response
