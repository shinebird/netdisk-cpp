#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <filesystem>
#include <utility>

#include <boost/asio/random_access_file.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::http
{
    namespace wire = boost::beast::http;

    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(browserDownload)
        {
            wire::request_parser<wire::string_body> body(std::move(parser));
            co_await wire::async_read(stream, buffer, body);
            auto& request = body.get();
            const auto host = request[wire::field::host];
            const bool prepare = request.target() == security::archive_prepare ||
                                 request.target() == security::file_prepare;
            const bool valid = request.count(wire::field::host) == 1 && !host.empty() &&
                               request.count(wire::field::origin) == 1 &&
                               utils::string::iequalsAscii(request[wire::field::origin],
                                                           "https://" + std::string(host)) &&
                               !request.count(wire::field::range);
            if (valid && prepare && request.count("username") == 1 && request.count("Token") == 1 &&
                !request["username"].empty() && !request["Token"].empty() &&
                request.count(wire::field::content_type) == 1 &&
                utils::string::iequalsAscii(request[wire::field::content_type], "application/json"))
                extra_data = std::move(request.body());
            else if (valid && !prepare && !security::archiveId(request.target()).empty() &&
                     request.count(wire::field::cookie) == 1 && !request.count("username") &&
                     !request.count("Token") && request.body().empty())
                extra_data = true;
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(request));
        }

        NETDISK_CONTROLLER_REQUEST(saveFile)
        {
            wire::request_parser<wire::string_body> body(std::move(parser));
            co_await wire::async_read(stream, buffer, body);
            auto& req = body.get();
            auto site = req["Sec-Fetch-Site"];
            if (!security::fileId(req.target()).empty() && req.count(wire::field::host) == 1 &&
                req.count(wire::field::cookie) == 1 && req.count(wire::field::origin) <= 1 &&
                req.count("Sec-Fetch-Site") <= 1 &&
                (site.empty() || site == "same-origin" || site == "none") &&
                !req.count("username") && !req.count("Token") && !req.count("Netdisk-Download") &&
                !req.count("Netdisk-If-Version") && req.count(wire::field::range) <= 1 &&
                (!req.count(wire::field::range) || !req[wire::field::range].empty()) &&
                !req.chunked())
                extra_data = true;
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(req));
        }
    } // namespace request

    namespace response
    {
        namespace
        {
            namespace fs = std::filesystem;
            namespace tx = service::transfer;
            namespace work = core::work;
            using Files = service::http::FileDownloads;
            using Ticket = service::http::FileDownloadTicket;

            auto inspect(std::string_view body, Ticket& ticket,
                         boost::asio::random_access_file& file) -> wire::status
            {
                using enum wire::status;
                boost::system::error_code ec;
                const auto json = boost::json::parse(body, ec);
                const auto* path =
                    json.is_object() ? json.as_object().if_contains("path") : nullptr;
                if (ec || !path || !path->is_string() || json.as_object().size() != 1)
                    return bad_request;
                try
                {
                    ticket.source_ = tx::localPath(path->as_string());
                    if (!ticket.source_.is_absolute())
                        return bad_request;
                    ticket.canonical_ = fs::canonical(ticket.source_);
                    if (utils::filesystem::reservedUploadPath(ticket.canonical_))
                        return forbidden;
                    const auto status = fs::status(ticket.canonical_);
                    if (fs::is_directory(status))
                    {
                        ticket.directory_ = true;
                        return ok;
                    }
                    if (!fs::is_regular_file(status))
                        return bad_request;
                    const auto name = tx::pathText(ticket.canonical_);
                    file.open(name.c_str(), boost::asio::file_base::read_only, ec);
                    if (ec)
                        return ec == boost::system::errc::permission_denied ? forbidden : not_found;
                    ticket.version_ = tx::snapshot(file).version_;
                    file.close();
                    return ok;
                }
                catch (const std::invalid_argument&)
                {
                    return bad_request;
                }
                catch (const std::system_error& error)
                {
                    const auto code = error.code();
                    if (code == std::errc::permission_denied ||
                        code == std::errc::operation_not_permitted)
                        return forbidden;
                    if (code == std::errc::no_such_file_or_directory ||
                        code == std::errc::not_a_directory)
                        return not_found;
                    if (code == std::errc::invalid_argument ||
                        code == std::errc::illegal_byte_sequence ||
                        code == std::errc::filename_too_long)
                        return bad_request;
                    return internal_server_error;
                }
            }

            auto prepareFile(Files& files, core::http::Connection& connection,
                             core::http::Config& config, std::any& extra)
                -> boost::cobalt::task<void>
            {
                auto* body = std::any_cast<std::string>(&extra);
                if (!body)
                    co_return co_await connection.errorReply(
                        wire::status::bad_request, "Invalid download preparation", config);
                auto ticket = std::make_shared<Ticket>();
                ticket->identity_ = security::downloadIdentity(connection);
                boost::asio::random_access_file file(co_await boost::cobalt::this_coro::executor);
                auto check = [&] { return inspect(*body, *ticket, file); };
                const auto status = co_await work::run(config.workers(), work::WorkKind::file,
                                                       check, config.workers().stopToken());
                if (status != wire::status::ok)
                    co_return co_await connection.errorReply(status, "Cannot prepare download",
                                                             config);
                const auto logout = security::sessionSignal(
                    ticket->identity_, config, wire::verb::post, security::file_prepare);
                const auto id = files.issue(ticket, logout);
                if (!id && (!logout.stop_possible() || logout.stop_requested()))
                    co_return co_await connection.errorReply(wire::status::unauthorized,
                                                             "Login expired", config);
                if (!id)
                    co_return co_await connection.errorReply(wire::status::too_many_requests,
                                                             "Too many pending downloads", config);
                wire::fields fields;
                fields.set(wire::field::cache_control, "no-store");
                fields.set(wire::field::set_cookie,
                           security::fileCookie(config, ticket->identity_, *id, false));
                const auto reply = boost::json::serialize(boost::json::object{
                    {    "downloadId",                                              *id},
                    {     "expiresIn", service::http::pending_download_lifetime.count()},
                    {     "directory",                               ticket->directory_},
                    {"rangeSupported",                                             true}
                });
                co_await connection.staticBodyReply(wire::status::ok, reply, reply.size(),
                                                    "application/json", config, fields);
            }

            auto saveFile(Files& files, core::http::Connection& connection,
                          core::http::Config& config, std::any& extra) -> boost::cobalt::task<void>
            {
                auto& request = connection.getRequestProxy();
                const auto target = request->target();
                const auto id = security::fileId(target);
                if (id.empty() || !std::any_cast<bool>(&extra))
                    co_return co_await connection.errorReply(wire::status::bad_request,
                                                             "Invalid download request", config);
                auto claim = files.claim(id, connection.user_id_, request->operator[]("Host"),
                                         !request->operator[](wire::field::range).empty());
                if (!claim)
                    co_return co_await connection.errorReply(claim.error(), "Download unavailable",
                                                             config);
                const auto& ticket = *claim->ticket_;
                boost::scope::scope_exit rollback(
                    [&]
                    {
                        if (claim->first_ && !ticket.ready_.load())
                            files.erase(id);
                    });
                if (!security::activeSession(ticket.identity_, config, wire::verb::get, target))
                {
                    files.erase(id);
                    co_return co_await connection.errorReply(wire::status::unauthorized,
                                                             "Login expired", config);
                }
                if (claim->first_)
                    claim->cookie_ = security::fileCookie(config, ticket.identity_, id, true);
                service::http::DownloadOptions options;
                options.source_ = ticket.source_;
                options.versioned_ = true;
                options.if_version_ = ticket.version_;
                co_await service::http::downloadFile(options, connection, config, &*claim);
            }
        } // namespace

        auto browserFile(std::shared_ptr<Files> files, bool prepare) -> core::http::ResponseHandler
        {
            return [files = std::move(files),
                    prepare](core::http::Connection& connection, const boost::urls::matches&,
                             core::http::Config& config, std::uint64_t, std::any& extra)
            {
                return prepare ? prepareFile(*files, connection, config, extra)
                               : saveFile(*files, connection, config, extra);
            };
        }
    } // namespace response
} // namespace netdisk::controller::http
