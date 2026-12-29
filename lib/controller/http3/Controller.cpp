#include "netdisk-cpp/controller/http3/Controller.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/DownloadParser.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/FileQuery.hpp"
#include "netdisk-cpp/controller/http/SockJSController.hpp"
#include "netdisk-cpp/controller/http/security/LoginController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"
#include "netdisk-cpp/service/http3/Download.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <any>
#include <exception>
#include <expected>
#include <filesystem>
#include <flat_map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

#include <proxy/v4/proxy.h>

namespace netdisk::controller::http3
{
    namespace detail
    {
        auto handleUpload(core::http3::ResponseStream& response, const core::http3::Request& req,
                          const boost::urls::matches&, core::http::Config& config, std::uint64_t)
            -> boost::cobalt::task<void>;
        auto handleUploadArchive(core::http3::ResponseStream& response,
                                 const core::http3::Request& req, const boost::urls::matches&,
                                 core::http::Config& config, std::uint64_t)
            -> boost::cobalt::task<void>;
        auto handleBatchUploadFiles(std::shared_ptr<service::http::BatchUploadReceipts> receipts,
                                    core::http3::ResponseStream& response,
                                    const core::http3::Request& req, const boost::urls::matches&,
                                    core::http::Config& config, std::uint64_t)
            -> boost::cobalt::task<void>;
        auto handleWriteUpload(core::http3::ResponseStream& response,
                               const core::http3::Request& req, const boost::urls::matches&,
                               core::http::Config& config, std::uint64_t)
            -> boost::cobalt::task<void>;
    } // namespace detail

    namespace
    {
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;
        namespace tx = service::transfer;
        namespace json = boost::json;
        namespace fs = std::filesystem;

        auto toBeastVerb(std::string_view method) -> wire::verb
        {
            if (method == "GET")
                return wire::verb::get;
            if (method == "POST")
                return wire::verb::post;
            if (method == "HEAD")
                return wire::verb::head;
            if (method == "OPTIONS")
                return wire::verb::options;
            if (method == "PUT")
                return wire::verb::put;
            if (method == "DELETE")
                return wire::verb::delete_;
            return wire::verb::unknown;
        }

        template <class Body>
        auto buildBeastRequest(const core::http3::Request& req, std::string body = {})
            -> wire::request<Body>
        {
            const auto verb = toBeastVerb(req.method_);
            wire::request<Body> beast_req(verb == wire::verb::unknown ? wire::verb::get : verb,
                                          req.target_, 11);
            if (!req.authority_.empty() && req.headerCount("host") == 0UZ)
                beast_req.set(wire::field::host, req.authority_);
            for (const auto& [k, v] : req.headers_)
                beast_req.insert(k, v);
            if constexpr (!std::is_same_v<Body, wire::empty_body>)
                beast_req.body() = std::move(body);
            return beast_req;
        }

        auto authorizeRequest(const core::http3::Request& req, core::http::Config& config,
                              std::int64_t& owner) -> bool
        {
            const auto verb = toBeastVerb(req.method_);
            if (verb == wire::verb::unknown)
                return false;
            auto beast_req = buildBeastRequest<wire::empty_body>(req);
            auto view = pro::make_proxy_view<core::http::proxy::Request>(beast_req);
            return http::security::verifyUserToken(view, config, owner, nullptr);
        }

        auto buildHeaders(const core::http3::Request& req, core::http::Config& config,
                          const wire::fields& extra) -> core::http3::Headers
        {
            wire::response<wire::empty_body> res{wire::status::ok, 11};
            for (const auto& field : extra)
                res.insert(field.name_string(), field.value());
            if (config.http3_port_ != 0 && req.method_ != "OPTIONS" &&
                res.find(wire::field::alt_svc) == res.end())
            {
                res.set(wire::field::alt_svc,
                        "h3=\":" + std::to_string(config.http3_port_) + "\"; ma=86400");
            }
            std::error_code ec;
            config.getCORS().addHeaders(req.target_,
                                        pro::make_proxy_view<core::http::proxy::Response>(res), ec);
            core::http3::Headers out;
            for (const auto& field : res)
                out.emplace_back(utils::string::toLowerAscii(field.name_string()),
                                 std::string(field.value()));
            return out;
        }

        class H3Backend final : public core::http::Connection::Backend
        {
            public:
                H3Backend(core::http3::ResponseStream& resp, const core::http3::Request& req)
                    : resp_(resp), req_(req)
                {
                }

                [[nodiscard]] auto responseStarted() const noexcept -> bool override
                {
                    return resp_.responseStarted();
                }

                void interruptStream() override { resp_.interrupt(); }

                auto streamReply(wire::status status, core::http::StreamSource source,
                                 std::optional<std::uint64_t> length, std::string_view mime_type,
                                 core::http::Config& config, const wire::fields& fields)
                    -> cobalt::task<void> override
                {
                    auto headers = buildHeaders(req_, config, fields);
                    co_await resp_.sendStream(static_cast<unsigned>(status), mime_type,
                                              std::move(source), length, headers,
                                              config.workers().stopToken());
                }

                auto staticBodyReply(wire::status status, std::string_view msg,
                                     std::size_t msg_size, std::string_view mime_type,
                                     core::http::Config& config, const wire::fields& extra_fields)
                    -> cobalt::task<void> override
                {
                    auto headers = buildHeaders(req_, config, extra_fields);
                    resp_.sendStaticBody(static_cast<unsigned>(status), mime_type,
                                         msg.substr(0, msg_size), headers);
                    co_return;
                }

            private:
                core::http3::ResponseStream& resp_;
                const core::http3::Request& req_;
        };

        template <class Prepare>
        auto adapt(core::http::ResponseHandler handler, Prepare prepare) -> core::http3::Handler
        {
            return [handler = std::move(handler), prepare = std::move(prepare)](
                       core::http3::ResponseStream& response, const core::http3::Request& req,
                       const boost::urls::matches& match, core::http::Config& config,
                       std::uint64_t conn_id) -> cobalt::task<void>
            {
                auto beast_req = buildBeastRequest<wire::string_body>(req, req.body_);
                std::any extra;
                co_await prepare(beast_req, req, config, response.user_id_, extra);
                H3Backend backend(response, req);
                core::http::Connection connection(backend);
                connection.user_id_ = response.user_id_;
                connection.setRequestProxy(
                    pro::make_proxy<core::http::proxy::Request>(std::move(beast_req)));
                co_await handler(connection, match, config, conn_id, extra);
            };
        }

        auto adaptSimple(core::http::ResponseHandler handler) -> core::http3::Handler
        {
            return adapt(std::move(handler),
                         [](wire::request<wire::string_body>&, const core::http3::Request&,
                            core::http::Config&, std::int64_t, std::any&) -> cobalt::task<void>
                         { co_return; });
        }

        auto adaptJson(core::http::ResponseHandler handler) -> core::http3::Handler
        {
            return adapt(std::move(handler),
                         [](wire::request<wire::string_body>&, const core::http3::Request& req,
                            core::http::Config&, std::int64_t,
                            std::any& extra) -> cobalt::task<void>
                         {
                             boost::system::error_code ec;
                             extra = json::parse(req.body_, ec);
                             co_return;
                         });
        }

        auto prepLogout(wire::request<wire::string_body>& req, const core::http3::Request&,
                        core::http::Config&, std::int64_t, std::any& extra) -> cobalt::task<void>
        {
            const auto origin = req[wire::field::origin];
            if (req.target() == "/service/session/logout" && req.count("username") == 1 &&
                req.count("Token") == 1 && !req["username"].empty() && !req["Token"].empty() &&
                req.count(wire::field::host) == 1 && !req[wire::field::host].empty() &&
                req.count(wire::field::origin) <= 1 &&
                (!req.count(wire::field::origin) ||
                 utils::string::iequalsAscii(origin,
                                             "https://" + std::string(req[wire::field::host]))) &&
                req.count(wire::field::content_type) == 1 &&
                utils::string::iequalsAscii(req[wire::field::content_type], "application/json"))
            {
                boost::system::error_code ec;
                auto parsed = json::parse(req.body(), ec);
                if (!ec && parsed.is_object())
                    extra = std::move(parsed);
            }
            co_return;
        }

        auto prepLogin(wire::request<wire::string_body>& req, const core::http3::Request&,
                       core::http::Config& config, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            boost::system::error_code parse_error;
            const auto json_value = json::parse(req.body(), parse_error);
            const auto* user_name_value = http::findStringField(json_value, "username");
            const auto* password_value = http::findStringField(json_value, "password");
            if (parse_error || user_name_value == nullptr || password_value == nullptr)
                co_return;
            auto authenticate = [username = std::string(user_name_value->c_str()),
                                 password = std::string(password_value->c_str()),
                                 users = config.getUserAuthenticator(),
                                 store = config.getUserStore()] -> std::optional<std::string>
            {
                auto user = (*store)->findByName(username);
                if (user.getId() == data::User::invalid_id_ || user.getPassword() != password)
                    return std::nullopt;
                return users->loginUser(user);
            };
            extra = co_await core::work::run(config.workers(), core::work::WorkKind::login,
                                             std::move(authenticate));
        }

        auto prepListFiles(wire::request<wire::string_body>& req, const core::http3::Request&,
                           core::http::Config&, std::int64_t, std::any& extra) -> cobalt::task<void>
        {
            boost::system::error_code ec;
            const auto json_value = json::parse(req.body(), ec);
            if (const auto* path = http::findStringField(json_value, "path"))
            {
                std::expected<fs::path, std::string> result;
                if (path->size() <= 1 || *path == "root")
                    result = std::unexpected("root");
                else
                {
                    std::string new_path = path->c_str();
#ifdef _WIN32
                    if (new_path.ends_with(':'))
                        new_path += "/";
#endif
                    const auto fs_path = http::detail::utf8Path(new_path);
                    if (fs_path.is_absolute())
                        result = fs_path;
                    else
                        result = std::unexpected("root");
                }
                extra = std::move(result);
            }
            co_return;
        }

        auto prepCheckExists(wire::request<wire::string_body>& req, const core::http3::Request&,
                             core::http::Config&, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            boost::system::error_code ec;
            const auto json_value = json::parse(req.body(), ec);
            std::optional<fs::path> fs_path;
            if (const auto* path = http::findStringField(json_value, "path"))
            {
                std::u8string new_path(path->begin(), path->end());
#ifdef _WIN32
                if (new_path.ends_with(u8':'))
                    new_path += u8'/';
#endif
                fs_path.emplace(new_path);
            }
            extra = std::move(fs_path);
            co_return;
        }

        auto prepBatchLinks(wire::request<wire::string_body>& req, const core::http3::Request&,
                            core::http::Config&, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            const auto origin = req[wire::field::origin];
            if (req.count("username") == 1 && req.count("Token") == 1 && !req["username"].empty() &&
                !req["Token"].empty() && req.count(wire::field::host) == 1 &&
                req.count(wire::field::origin) <= 1 &&
                (!req.count(wire::field::origin) ||
                 utils::string::iequalsAscii(origin,
                                             "https://" + std::string(req[wire::field::host]))) &&
                req.count(wire::field::content_type) == 1 &&
                utils::string::iequalsAscii(req[wire::field::content_type], "application/json") &&
                !req.count(wire::field::range) && !req.target().contains('?'))
                extra = req.body();
            co_return;
        }

        auto prepBatchItem(wire::request<wire::string_body>& req, const core::http3::Request&,
                           core::http::Config& config, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            const auto target = req.target();
            const auto query = target.find("?key=");
            if (config.batches_ && target.starts_with(http::security::batch_item) &&
                query != target.npos && req.count(wire::field::host) == 1 &&
                req.count(wire::field::range) <= 1 &&
                (!req.count(wire::field::range) || !req[wire::field::range].empty()) &&
                req.count(wire::field::if_range) <= 1)
            {
                if (auto grant = config.batches_->lookup(
                        target.substr(http::security::batch_item.size(),
                                      query - http::security::batch_item.size()),
                        target.substr(query + 5)))
                    extra = std::move(*grant);
            }
            co_return;
        }

        auto prepBatchDownloadFile(wire::request<wire::string_body>& req,
                                   const core::http3::Request&, core::http::Config&, std::int64_t,
                                   std::any& extra) -> cobalt::task<void>
        {
            const auto parsed = boost::urls::parse_uri_reference(req.target());
            if (!parsed)
            {
                extra = false;
                co_return;
            }
            const auto params = parsed->params();
            const auto username = http::detail::queryParam(params, "username");
            const auto token = http::detail::queryParam(params, "token");
            const auto path = http::detail::queryParam(params, "path");
            const auto domain = http::detail::queryParam(params, "domain");
            const auto move_path = http::detail::queryParam(params, "movePath");
            if (!http::hasAllRequestParams(username, token, path, domain))
            {
                extra = false;
                co_return;
            }
            const auto decoded_path = utils::url::decodeBase64(path).value_or("");
            const auto decoded_domain = utils::url::decodeBase64(domain).value_or("");
            if (!http::hasAllRequestParams(decoded_path, decoded_domain))
            {
                extra = false;
                co_return;
            }
            extra = std::flat_map<std::string, std::string>{
                { "username",       username},
                {    "token",          token},
                {     "path",   decoded_path},
                {   "domain", decoded_domain},
                {"move_path",      move_path},
            };
            co_return;
        }

        auto prepBatchZip(wire::request<wire::string_body>& req, const core::http3::Request&,
                          core::http::Config&, std::int64_t, std::any& extra) -> cobalt::task<void>
        {
            extra = http::detail::parseDownload(req.target(), true);
            co_return;
        }

        auto prepDeltaDownload(wire::request<wire::string_body>& req, const core::http3::Request&,
                               core::http::Config&, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            extra = std::make_pair(req["Netdisk-Delta-Preflight"] == "1", req.body());
            co_return;
        }

        auto prepBrowserDownload(wire::request<wire::string_body>& req, const core::http3::Request&,
                                 core::http::Config&, std::int64_t, std::any& extra)
            -> cobalt::task<void>
        {
            const auto host = req[wire::field::host];
            const bool prepare = req.target() == http::security::archive_prepare ||
                                 req.target() == http::security::file_prepare;
            const bool valid = req.count(wire::field::host) == 1 && !host.empty() &&
                               req.count(wire::field::origin) == 1 &&
                               utils::string::iequalsAscii(req[wire::field::origin],
                                                           "https://" + std::string(host)) &&
                               !req.count(wire::field::range);
            if (valid && prepare && req.count("username") == 1 && req.count("Token") == 1 &&
                !req["username"].empty() && !req["Token"].empty() &&
                req.count(wire::field::content_type) == 1 &&
                utils::string::iequalsAscii(req[wire::field::content_type], "application/json"))
                extra = req.body();
            else if (valid && !prepare && !http::security::archiveId(req.target()).empty() &&
                     req.count(wire::field::cookie) == 1 && !req.count("username") &&
                     !req.count("Token") && req.body().empty())
                extra = true;
            co_return;
        }

        auto prepSaveFile(wire::request<wire::string_body>& req, const core::http3::Request&,
                          core::http::Config&, std::int64_t, std::any& extra) -> cobalt::task<void>
        {
            const auto site = req["Sec-Fetch-Site"];
            if (!http::security::fileId(req.target()).empty() &&
                req.count(wire::field::host) == 1 && req.count(wire::field::cookie) == 1 &&
                req.count(wire::field::origin) <= 1 && req.count("Sec-Fetch-Site") <= 1 &&
                (site.empty() || site == "same-origin" || site == "none") &&
                !req.count("username") && !req.count("Token") && !req.count("Netdisk-Download") &&
                !req.count("Netdisk-If-Version") && req.count(wire::field::range) <= 1 &&
                (!req.count(wire::field::range) || !req[wire::field::range].empty()))
                extra = true;
            co_return;
        }

        auto handleOptions(core::http3::ResponseStream& response, const core::http3::Request& req,
                           const boost::urls::matches&, core::http::Config& config, std::uint64_t)
            -> cobalt::task<void>
        {
            const auto headers = buildHeaders(req, config, {});
            response.sendStaticBody(204U, "text/html", {}, headers);
            co_return;
        }

        auto handleDownload(core::http3::ResponseStream& response, const core::http3::Request& req,
                            const boost::urls::matches&, core::http::Config& config, std::uint64_t)
            -> cobalt::task<void>
        {
            auto opts = http::detail::parseDownload(req.target_, false);
            if (opts && (req.headerCount("netdisk-download") != 0UZ ||
                         req.headerCount("netdisk-if-version") != 0UZ))
            {
                const auto dl_hdr = req.header("netdisk-download");
                const auto if_ver = req.header("netdisk-if-version");
                if (req.headerCount("netdisk-download") != 1UZ || dl_hdr != "file-v1" ||
                    req.headerCount("netdisk-if-version") > 1UZ || req.headerCount("range") > 1UZ ||
                    (req.headerCount("netdisk-if-version") != 0UZ && if_ver.empty()) ||
                    opts->profile_ || !std::get<fs::path>(opts->source_).is_absolute())
                {
                    opts.reset();
                }
                else
                {
                    opts->versioned_ = true;
                    opts->if_version_.assign(if_ver);
                }
            }
            if (!opts)
            {
                response.errorReply(400U, "Invalid download parameters");
                co_return;
            }
            co_await service::http3::downloadFile(*opts, req, response, config);
        }

        auto handleDownloadArchive(core::http3::ResponseStream& response,
                                   const core::http3::Request& req, const boost::urls::matches&,
                                   core::http::Config& config, std::uint64_t) -> cobalt::task<void>
        {
            boost::system::error_code ec;
            const auto value = json::parse(req.body_, ec);
            if (ec)
            {
                response.errorReply(400U, "Invalid archive request");
                co_return;
            }
            auto parsed = http::detail::parseArchive(value);
            if (value.is_object() && value.as_object().contains("incremental"))
            {
                parsed = std::unexpected(wire::status::bad_request);
                try
                {
                    if (config.tasks_ && value.as_object().size() == 1)
                    {
                        const auto key =
                            service::http::decodeTicket(value.at("incremental").as_object());
                        auto plan =
                            config.tasks_->incremental_.consume(response.user_id_, key, true);
                        parsed = plan->source_;
                        parsed->incremental_ = std::move(plan);
                    }
                }
                catch (const std::exception&)
                {
                }
            }
            if (!parsed)
            {
                response.errorReply(static_cast<unsigned>(parsed.error()),
                                    "Invalid archive request");
                co_return;
            }
            if (!req.header("range").empty())
            {
                response.errorReply(400U, "Invalid archive request");
                co_return;
            }
            co_await service::http3::downloadArchive(*parsed, response, config);
        }
    } // namespace

    void registerAll(core::http3::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts,
                     http::SharedDownloads shared)
    {
        // Phase 1 high-throughput download fast paths.
        server.addHandler("GET", "/service/file/download", handleDownload);
        server.addHandler("POST", "/service/file/download/archive", handleDownloadArchive,
                          tx::archive_request_bytes);
        server.addHandler("GET", "/service/capabilities",
                          adaptSimple(http::response::capabilities));
        server.addHandler("GET", "/service/server/status",
                          adaptSimple(http::response::serverStatus));

        // Phase 2A: streaming uploads & resumable upload endpoints.
        const core::http3::RouteOptions streaming_opts{.body_limit_ = 0UZ,
                                                       .streaming_request_ = true};
        server.addHandler("POST", "/service/file/upload", detail::handleUpload, streaming_opts);
        server.addHandler("POST", "/service/file/upload/archive", detail::handleUploadArchive,
                          streaming_opts);
        server.addHandler("POST", "/service/file/upload/archive/receipt",
                          adaptJson(http::response::archiveReceipt), 4096UZ);
        server.addHandler("POST", "/service/file/batchUploadFiles",
                          std::bind_front(detail::handleBatchUploadFiles, receipts),
                          streaming_opts);
        for (const auto route :
             {"/service/file/uploads/begin", "/service/file/uploads/status",
              "/service/file/uploads/list", "/service/file/uploads/commit",
              "/service/file/uploads/abort", "/service/file/uploads/delta/preflight",
              "/service/file/uploads/delta/preflight/signatures",
              "/service/file/uploads/delta/signatures"})
        {
            server.addHandler("POST", route, adaptJson(http::response::resumableUpload),
                              64UZ * 1024UZ);
        }
        server.addHandler("POST", "/service/file/uploads/write", detail::handleWriteUpload,
                          streaming_opts);
        server.addHandler("POST", "/service/file/uploads/delta/write", detail::handleWriteUpload,
                          streaming_opts);

        // Phase 2B: delta plan, batch downloads, queries, preview, session, auth, preflight,
        // verification, transfer control, legacy utils, browser tickets, and CORS preflight.
        server.addHandler("POST", "/service/file/download/delta/plan",
                          adapt(http::response::deltaDownload, prepDeltaDownload), 2400UZ * 1024UZ);
        server.addHandler("GET", "/service/file/batchDownload/zip",
                          adapt(http::response::download, prepBatchZip));
        server.addHandler("GET", "/service/file/batchDownload",
                          adapt(http::response::batchDownloadFile, prepBatchDownloadFile));
        for (const auto method : {"GET", "HEAD"})
            server.addHandler(method, "/service/file/batchDownload/item/{name}",
                              adapt(http::response::batchItem, prepBatchItem), 0UZ);
        for (const auto route :
             {"/service/file/batchDownload/create", "/service/file/batchDownload/list",
              "/service/file/batchDownload/revoke"})
        {
            server.addHandler("POST", route, adapt(http::response::batchLinks, prepBatchLinks),
                              256UZ * 1024UZ);
        }

        server.addHandler("POST", "/service/file/list", adaptJson(http::response::fileListing()),
                          256UZ * 1024UZ);
        server.addHandler("POST", "/service/file/info", adaptJson(http::response::fileInfo),
                          256UZ * 1024UZ);
        server.addHandler("POST", "/service/file/search", adaptJson(http::response::fileSearch),
                          256UZ * 1024UZ);
        server.addHandler("POST", "/service/file/listFiles",
                          adapt(http::response::getShareableFiles, prepListFiles), 256UZ * 1024UZ);
        server.addHandler("POST", "/service/file/checkFileExists",
                          adapt(http::response::checkFileExists, prepCheckExists), 256UZ * 1024UZ);

        server.addHandler("GET", "/service/preview/fileIcon",
                          adaptSimple(http::response::fileIcon));
        server.addHandler("POST", "/service/preview/fileIcon", adaptJson(http::response::fileIcon),
                          256UZ * 1024UZ);

        server.addHandler("POST", "/service/session/logout",
                          adapt(http::security::response::logout, prepLogout), 16UZ * 1024UZ);
        server.addHandler("POST", "/login", adapt(http::security::response::login, prepLogin));
        server.addHandler("POST", "/service/websocket/ticket",
                          adaptJson(http::response::websocketTicket));
        server.addHandler("GET", "/webSocket/downloadAndExtract/info",
                          adaptSimple(http::response::sockjsInfo));
        server.addHandler("GET", "/webSocket/batchUploadFiles/info",
                          adaptSimple(http::response::sockjsInfo));

        for (const auto route : {"/service/file/archive/resume/open",
                                 "/service/file/archive/resume/prepare",
                                 "/service/file/archive/resume/status",
                                 "/service/file/archive/resume/checkpoints",
                                 "/service/file/archive/resume/pause",
                                 "/service/file/archive/resume/abort",
                                 "/service/file/archive/resume/preflight",
                                 "/service/file/archive/incremental/preflight/open",
                                 "/service/file/archive/incremental/preflight/finish",
                                 "/service/file/archive/incremental/open",
                                 "/service/file/archive/incremental/step",
                                 "/service/file/archive/incremental/seal",
                                 "/service/file/archive/incremental/status",
                                 "/service/file/archive/incremental/cancel",
                                 "/service/file/archive/preflight/open",
                                 "/service/file/archive/preflight/status",
                                 "/service/file/archive/preflight/select",
                                 "/service/file/archive/preflight/cancel",
                                 "/service/file/archive/preflight/source",
                                 "/service/file/archive/preflight/destination"})
        {
            server.addHandler("POST", route, adaptJson(http::response::archivePreflight),
                              1024UZ * 1024UZ);
        }
        for (const auto route : {"/service/file/verify/open", "/service/file/verify/status",
                                 "/service/file/verify/cancel", "/service/file/verify/run",
                                 "/service/file/verify/scan", "/service/file/verify/digests"})
        {
            server.addHandler("POST", route, adaptJson(http::response::integrityVerification),
                              1024UZ * 1024UZ);
        }
        for (const auto route :
             {"/service/transfer/preflight/upload", "/service/transfer/preflight/extract",
              "/service/transfer/extract", "/service/transfer/upload", "/service/transfer/list",
              "/service/transfer/status", "/service/transfer/stop", "/service/transfer/verify",
              "/service/transfer/limited/upload", "/service/transfer/limited/extract",
              "/service/transfer/limit", "/service/transfer/manage", "/service/transfer/rename"})
        {
            server.addHandler("POST", route, adaptJson(http::response::transferTask),
                              1024UZ * 1024UZ);
        }
        server.addHandler("POST", "/service/util/loginUploadPeer",
                          adaptJson(http::response::loginUploadPeer));
        server.addHandler("POST", "/service/util/batchUploadFiles",
                          adaptJson(http::response::sendBatchUpload));
        server.addHandler("POST", "/service/util/downloadAndExtract",
                          adaptJson(http::response::downloadAndExtract));
        server.addHandler("POST", "/service/util/stopTransfer",
                          adaptJson(http::response::stopTransfer));

        const auto files =
            shared.files_ ? std::move(shared.files_)
                          : std::make_shared<service::http::FileDownloads>(
                                server.getExecutor(), server.getConfig().workers().drainToken());
        const auto tickets =
            shared.tickets_ ? std::move(shared.tickets_)
                            : std::make_shared<service::http::ArchiveTickets>(
                                  server.getExecutor(), server.getConfig().workers().drainToken());
        server.addHandler("POST", http::security::file_prepare,
                          adapt(http::response::browserFile(files, true), prepBrowserDownload),
                          256UZ * 1024UZ);
        server.addHandler("GET", "/service/file/download/save/{id}",
                          adapt(http::response::browserFile(files, false), prepSaveFile), 0UZ);
        server.addHandler("POST", http::security::archive_prepare,
                          adapt(http::response::browserArchive(tickets, true), prepBrowserDownload),
                          service::http::ArchiveTickets::request_limit);
        server.addHandler(
            "POST", http::security::archive_save,
            adapt(http::response::browserArchive(tickets, false), prepBrowserDownload), 0UZ);

        server.addHandler("OPTIONS", "/{path+}", handleOptions, 0UZ);
        server.setAuthorizationHandler(authorizeRequest);
    }
} // namespace netdisk::controller::http3
