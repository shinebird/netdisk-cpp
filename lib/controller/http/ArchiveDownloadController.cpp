#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ContentPreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"

#include <expected>
#include <utility>

#include <boost/asio/post.hpp>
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

    NETDISK_CONTROLLER_RESPONSE(archivePreflight)
    {
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        auto* tasks = config.tasks_;
        if (!tasks)
            co_return co_await connection.errorReply(wire::status::service_unavailable,
                                                     "Preflight unavailable", config);
        auto stop = config.workers().stopToken();
        auto& value = std::any_cast<const json::value&>(extra_data);
        auto target = connection.getRequestProxy()->target();
        auto status = wire::status::bad_request;
        bool streaming = false;
        try
        {
            auto& obj = value.as_object();
            auto& header = connection.getRequestProxy();
            const auto id = service::http::preflightId(header->operator[]("Netdisk-Preflight-Id"),
                                                       header->count("Netdisk-Preflight-Id"));

            if (target.starts_with("/service/file/archive/incremental/") ||
                target.starts_with("/service/file/archive/resume/"))
            {
                auto frame = service::http::decodeFrame(obj);
                const auto action = target.substr(
                    std::string_view(target.starts_with("/service/file/archive/resume/")
                                         ? "/service/file/archive/"
                                         : "/service/file/archive/incremental/")
                        .size());
                auto result = co_await tasks->incremental_.exchange(
                    config.workers(), connection.user_id_, action, frame, stop);
                auto body = json::serialize(service::http::encodeFrame(result));
                streaming = true;
                co_return co_await connection.staticBodyReply(wire::status::ok, body, body.size(),
                                                              "application/json", config);
            }
            if (target.ends_with("/open") || target.ends_with("/status") ||
                target.ends_with("/cancel") || target.ends_with("/select"))
            {
                if (!id.empty() || obj.size() != (target.ends_with("/select") ? 3 : 1))
                    throw std::invalid_argument("Invalid preflight request");
                tx::PreflightProgress snapshot;
                if (target.ends_with("/open"))
                    snapshot =
                        tasks->sessions_.open(connection.user_id_, obj.at("kind").as_string());
                else
                {
                    auto session = tasks->sessions_.find(
                        connection.user_id_, std::string(obj.at("preflightId").as_string()));
                    if (target.ends_with("/cancel"))
                        session->cancel();
                    else if (target.ends_with("/select"))
                        session->select(std::string(obj.at("batchToken").as_string()),
                                        service::http::decodeIndexes(obj.at("indexes").as_array()));
                    else
                        session->touch();
                    snapshot = session->snapshot();
                }
                auto body = json::serialize(service::http::encodeProgress(snapshot));
                streaming = true;
                co_return co_await connection.staticBodyReply(wire::status::ok, body, body.size(),
                                                              "application/json", config);
            }
            if (target == "/service/file/archive/preflight/source")
            {
                auto request = parseArchive(obj.at("selection"));
                if (!request)
                    throw std::invalid_argument("Invalid selection");
                const bool manifest =
                    obj.contains("includeManifest") && obj.at("includeManifest").as_bool();
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, connection.user_id_,
                                         "source", id, stop);
                stop = session.token();

                const bool content =
                    obj.contains("compareContent") && obj.at("compareContent").as_bool();
                if (content && (!manifest || id.empty() ||
                                request->links_ != utils::compression::ArchiveLinks::off))
                    throw std::invalid_argument("Invalid content source");
                tx::PreflightScan scan(std::move(*request), &session.progress(), content);
                tx::ContentStream stream{content};
                // Keep the interruption scoped to this reply, even if a late post runs on a reused
                // connection.
                auto lifetime = std::make_shared<int>(0);
                std::stop_callback interrupt(stop,
                                             [ex = co_await cobalt::this_coro::executor,
                                              weak = std::weak_ptr(lifetime), &connection]
                                             {
                                                 boost::asio::post(
                                                     ex,
                                                     [weak, &connection]
                                                     {
                                                         if (weak.lock())
                                                             connection.interruptStream();
                                                     });
                                             });
                bool done = false;
                auto next = [&]() -> cobalt::task<std::optional<std::string>>
                {
                    if (done)
                        co_return std::nullopt;
                    auto batch = co_await stream.next(config.workers(), scan, session);
                    auto run = [&]
                    {
                        json::object line{
                            {"scanned", std::to_string(batch.scanned_)}
                        };
                        if (content)
                            line["contentVersion"] = 1;
                        if (!batch.token_.empty())
                            line["batchToken"] = batch.token_;
                        if (batch.digests_)
                        {
                            line["digestBatch"] = true;
                            line["digests"] = service::http::encodeDigests(*batch.digests_);
                        }
                        else if (batch.summary_)
                        {
                            session.complete(*batch.summary_);
                            line["summary"] = service::http::encodeReport(*batch.summary_);
                            done = true;
                        }
                        else if (manifest)
                            line["entries"] = service::http::encodeEntries(batch.entries_);
                        return json::serialize(line) + "\n";
                    };
                    co_return co_await work::run(config.workers(), work::WorkKind::file, run, stop);
                };
                streaming = true;
                co_return co_await connection.streamReply(
                    wire::status::ok, core::http::fromChunks<std::string>(next), std::nullopt,
                    "application/x-ndjson", config);
            }
            if (target == "/service/file/archive/preflight/destination")
            {

                auto mode = obj.contains("contentMode")
                                ? std::string(obj.at("contentMode").as_string())
                                : std::string{};
                auto token = obj.contains("batchToken")
                                 ? std::string(obj.at("batchToken").as_string())
                                 : std::string{};
                if ((!mode.empty() && (id.empty() || (mode != "probe" && mode != "compare"))) ||
                    (mode == "compare") != !token.empty() ||
                    (mode == "compare") != obj.contains("digests"))
                    throw std::invalid_argument("Invalid content mode");
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, connection.user_id_,
                                         "destination", id, stop, token);
                tx::Manifest manifest;
                tx::Digests digests;
                tx::DestinationCheck check;
                if (mode == "compare")
                {
                    if (obj.size() != 3)
                        throw std::invalid_argument("Unexpected comparison fields");
                    digests = service::http::decodeDigests(obj.at("digests").as_array());
                }
                else
                {
                    if (mode == "probe")
                        check.mode_ = tx::PreflightMode::content;
                    check.conflict_ = service::http::skipwire::policyOf(obj, false);
                    check.directory_ =
                        obj.at(service::http::skipwire::directory(check.conflict_)).as_string();
                    check.method_ = obj.at("method").as_string();
                    check.codec_ = obj.at("codec").as_string();
                    if (auto* n = obj.if_contains("level"))
                        check.level_ = n->to_number<int>();
                    if (obj.at("confirmed").as_bool())
                    {
                        if (skipsExisting(check.conflict_))
                            throw std::invalid_argument("Mixed archive policies");
                        check.conflict_ = utils::compression::ArchiveConflictPolicy::overwrite;
                    }
                    check.links_ = tx::linkMode(obj.at("links").as_string());
                    auto& entries = obj.at("entries").as_array();
                    if (json::serialize(entries).size() > tx::manifest_bytes)
                        throw std::invalid_argument("Manifest too large");

                    manifest = service::http::decodeEntries(entries);
                }
                auto report =
                    co_await tx::destinationBatch(config.workers(), session, check, manifest,
                                                  tasks->allow_archive_links_, digests);
                auto body = json::serialize(service::http::encodeReport(report));
                streaming = true;
                co_return co_await connection.staticBodyReply(wire::status::ok, body, body.size(),
                                                              "application/json", config);
            }
        }
        catch (const tx::SessionError& error)
        {
            status = error.missing_ ? wire::status::not_found : wire::status::conflict;
        }
        catch (const work::WorkException&)
        {
            if (streaming)
                throw;
            status = wire::status::service_unavailable;
        }
        catch (const std::exception&)
        {
            if (streaming)
                throw;
        }
        co_await connection.errorReply(status, "Invalid archive preflight", config);
    }

    NETDISK_CONTROLLER_RESPONSE(downloadArchive)
    {
        auto request = parseArchive(std::any_cast<const boost::json::value&>(extra_data));
        const auto& value = std::any_cast<const boost::json::value&>(extra_data);
        if (value.is_object() && value.as_object().contains("incremental"))
        {
            request = std::unexpected(wire::status::bad_request);
            try
            {
                if (config.tasks_ && value.as_object().size() == 1)
                {
                    auto key = service::http::decodeTicket(value.at("incremental").as_object());
                    auto plan = config.tasks_->incremental_.consume(connection.user_id_, key, true);
                    request = plan->source_;
                    request->incremental_ = std::move(plan);
                }
            }
            catch (const std::exception&)
            {
            }
        }

        if (!request)
            co_return co_await connection.errorReply(request.error(), "Invalid archive request",
                                                     config);
        if (!connection.getRequestProxy()->operator[](boost::beast::http::field::range).empty())
            co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                     "Invalid archive request", config);
        co_await service::http::downloadArchive(*request, connection, config);
    }
} // namespace netdisk::controller::http::response
