#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"

#include <expected>
#include <utility>

#include <boost/json.hpp>

namespace netdisk::controller::http::response
{
    namespace
    {
        namespace wire = boost::beast::http;
        namespace tx = service::transfer;
        namespace work = core::work;
        using Tickets = service::http::ArchiveTickets;
        static_assert(Tickets::request_limit == tx::archive_request_bytes);
        auto parseArchive(const boost::json::value& body)
            -> std::expected<tx::ArchiveRequest, wire::status>
        {
            const auto* object = body.if_object();
            if (!object)
                return std::unexpected(wire::status::bad_request);
            const auto* paths = object->if_contains("paths");
            tx::ArchiveRequest request;
            if (const auto* tree = object->if_contains("tree"))
            {
                if (paths || !tree->is_object() || tree->as_object().size() != 2)
                    return std::unexpected(wire::status::bad_request);
                const auto* base = tree->as_object().if_contains("basePath");
                if (!base || !base->is_string())
                    return std::unexpected(wire::status::bad_request);
                request.base_path_.emplace(base->as_string());
                paths = tree->as_object().if_contains("paths");
            }
            if (!paths || !paths->is_array())
                return std::unexpected(wire::status::bad_request);
            if (request.base_path_ && paths->as_array().size() > tx::archive_tree_selections)
                return std::unexpected(wire::status::payload_too_large);
            for (const auto& path : paths->as_array())
            {
                if (!path.is_string())
                    return std::unexpected(wire::status::bad_request);
                request.paths_.emplace_back(path.as_string());
            }
            for (const auto& [key, value] : *object)
            {
                if (key == "paths" || key == "tree")
                    continue;
                if (key == "preserveLinks" && value == true)
                {
                    request.links_ = utils::compression::ArchiveLinks::strict;
                    continue;
                }
                if (key == "method" && value.is_string())
                    request.method_ = value.as_string();
                else if (key == "codec" && value.is_string())
                    request.codec_ = value.as_string();
                else if (key == "level" && value.is_int64() && std::in_range<int>(value.as_int64()))
                    request.level_ = static_cast<int>(value.as_int64());
                else
                    return std::unexpected(wire::status::bad_request);
            }
            return request;
        }
        auto decode(std::string_view body) -> std::expected<tx::ArchiveRequest, wire::status>
        {
            boost::system::error_code ec;
            auto json = boost::json::parse(body, ec);
            if (ec)
                return std::unexpected(wire::status::bad_request);
            return parseArchive(json);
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
                    return request.error();
                const auto plan = tx::prepareArchive(*request, stop);
                return plan ? wire::status::ok : service::http::archiveStatus(plan.error());
            };
            const auto status = co_await work::run(workers, work::WorkKind::file, check, stop);
            if (status != wire::status::ok)
                co_return co_await connection.errorReply(status, "Cannot prepare archive", config);
            auto& request = connection.getRequestProxy();
            const std::string authority(request->operator[]("Host"));
            auto identity = security::downloadIdentity(connection);
            const auto logout = security::sessionSignal(identity, config, wire::verb::post,
                                                        security::archive_prepare);
            const auto id = tickets.issue({std::move(identity), std::move(*body)}, logout);
            if (!id && (!logout.stop_possible() || logout.stop_requested()))
                co_return co_await connection.errorReply(wire::status::unauthorized,
                                                         "Login expired", config);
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
            if (!security::activeSession(ticket->identity_, config, wire::verb::post,
                                         security::archive_save))
                co_return co_await connection.errorReply(wire::status::unauthorized,
                                                         "Login expired", config);
            auto parse = [&] { return decode(ticket->request_); };
            const auto selection = co_await work::run(config.workers(), work::WorkKind::file, parse,
                                                      config.workers().stopToken());
            if (!selection)
                co_return co_await connection.errorReply(selection.error(),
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
        if (!request)
            co_return co_await connection.errorReply(request.error(), "Invalid archive request",
                                                     config);
        if (!connection.getRequestProxy()->operator[](boost::beast::http::field::range).empty())
            co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                     "Invalid archive request", config);
        co_await service::http::downloadArchive(*request, connection, config);
    }
} // namespace netdisk::controller::http::response
