#include "netdisk-cpp/controller/http3/Controller.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/DownloadParser.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http3/Download.hpp"

#include <exception>
#include <string>
#include <string_view>

#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>

#include <proxy/v4/proxy.h>

namespace netdisk::controller::http3
{
    namespace
    {
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;
        namespace tx = service::transfer;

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
            return wire::verb::unknown;
        }

        auto authorizeRequest(const core::http3::Request& req, core::http::Config& config,
                              std::int64_t& owner) -> bool
        {
            const auto verb = toBeastVerb(req.method_);
            if (verb == wire::verb::unknown)
                return false;
            wire::request<wire::empty_body> beast_req(verb, req.target_, 11);
            if (!req.authority_.empty())
                beast_req.set(wire::field::host, req.authority_);
            for (const auto& [k, v] : req.headers_)
                beast_req.insert(k, v);
            auto view = pro::make_proxy_view<core::http::proxy::Request>(beast_req);
            return http::security::verifyUserToken(view, config, owner, nullptr);
        }

        auto isAdmin(const core::http3::Request& req, core::http::Config& config,
                     std::int64_t user_id) -> bool
        {
            const auto name = req.header("username");
            const auto token = req.header("token");
            if (name.empty() || token.empty())
                return false;
            const auto principal =
                config.getUserAuthenticator()->authenticate(std::string(token), name);
            return principal && principal->id_ == user_id &&
                   principal->auth_ == data::User::Auth::administrator;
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
                    opts->profile_ || !std::get<std::filesystem::path>(opts->source_).is_absolute())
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
            const auto value = boost::json::parse(req.body_, ec);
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

        auto handleCapabilities(core::http3::ResponseStream& response,
                                const core::http3::Request& req, const boost::urls::matches&,
                                core::http::Config& config, std::uint64_t) -> cobalt::task<void>
        {
            const std::string body =
                http::capabilitiesJson(config, isAdmin(req, config, response.user_id_));
            core::http3::Headers headers{
                {"cache-control", "private, no-store"},
            };
            if (config.http3_port_ != 0)
                headers.emplace_back("alt-svc", "h3=\":" + std::to_string(config.http3_port_) +
                                                    "\"; ma=86400");
            response.sendStaticBody(200U, "application/json", body, headers);
            co_return;
        }
    } // namespace

    void registerAll(core::http3::Server& server)
    {
        server.addHandler("GET", "/service/file/download", handleDownload);
        server.addHandler("POST", "/service/file/download/archive", handleDownloadArchive,
                          tx::archive_request_bytes);
        server.addHandler("GET", "/service/capabilities", handleCapabilities);
        server.setAuthorizationHandler(authorizeRequest);
    }
} // namespace netdisk::controller::http3
