#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/UploadParser.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/data/User.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <charconv>

#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        namespace http = boost::beast::http;
    } // namespace

    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(batchUploadFiles,
                                   std::shared_ptr<service::http::BatchUploadReceipts> receipts)
        {
            auto destination =
                detail::decodeUploadPath(std::string(parser.get()["targetPath"]), true);
            auto method = std::string(parser.get()["method"]);
            if (utils::compression::findProfile(method, {}) == nullptr)
            {
                detail::invalidUploadInfo();
            }
            auto flow =
                service::http::bodyFlow(config.workers(), std::any_cast<std::int64_t>(extra_data),
                                        service::transfer::Direction::receive);
            auto permit = co_await config.workers().acquire(core::work::WorkKind::stream_input);
            http::request_parser<http::buffer_body> body{std::move(parser)};
            if (!body.is_done() &&
                utils::string::iequalsAscii(body.get()[http::field::expect], "100-continue"))
            {
                http::response<http::empty_body> interim{http::status::continue_,
                                                         body.get().version()};
                co_await http::async_write(stream, interim, boost::cobalt::use_op);
            }
            utils::compression::FileStarted file_started;
            const auto header = body.get()["remoteId"];
            if (!header.empty())
            {
                service::http::BatchUploadReceipts::Id session_id{};
                const auto* end = std::to_address(header.end());
                const auto result =
                    std::from_chars(std::to_address(header.begin()), end, session_id);
                if (result.ec == std::errc{} && result.ptr == end && session_id > 0)
                {
                    auto view = pro::make_proxy_view<core::http::proxy::Request>(body.get());
                    std::int64_t owner = data::User::invalid_id_;
                    if (security::verifyUserToken(view, config, owner) &&
                        owner != data::User::invalid_id_)
                        file_started = co_await receipts->fileStarted(owner, session_id);
                }
            }
            const bool upgraded = utils::ssl::swapTlsBuffers(stream, 64UZ * 1024, 0);
            boost::scope::scope_exit restore_tls(
                [&]
                {
                    if (upgraded && body.get().keep_alive())
                        (void)utils::ssl::swapTlsBuffers(stream, 0, 0);
                });
            buffer.reserve(64U * 1024U);
            extra_data = co_await service::http::receiveBatchArchive(
                service::http::pacedSource(core::http::fromHttpBody(stream, buffer, body), flow,
                                           config.workers().stopToken()),
                std::move(destination), std::move(method), permit, std::move(file_started),
                {.stop_ = config.workers().stopToken()});
            body.get().body() = {};
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }

        NETDISK_CONTROLLER_REQUEST(upload)
        {
            const auto options = detail::parseUploadInfo(parser.get()["info"]);
            auto [request, stored] = co_await service::http::uploadFile(
                options, parser, stream, buffer, config.workers(),
                std::any_cast<std::int64_t>(extra_data));
            extra_data = stored;
            co_return std::move(request);
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(batchUploadFiles)
        {
            const auto status = std::any_cast<http::status>(extra_data);
            if (status != http::status::ok)
            {
                co_return co_await connection.errorReply(status, http::obsolete_reason(status),
                                                         config);
            }
            co_await connection.staticBodyReply(status, "", 0, "application/octet-stream", config);
        }

        NETDISK_CONTROLLER_RESPONSE(upload)
        {
            const std::string_view body = std::any_cast<bool>(extra_data) ? "true" : "false";
            co_await connection.staticBodyReply(boost::beast::http::status::ok, body, body.size(),
                                                "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
