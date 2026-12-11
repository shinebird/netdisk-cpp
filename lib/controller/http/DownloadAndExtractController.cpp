#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::http
{
    namespace json = boost::json;
    namespace http = boost::beast::http;
    namespace svc = service::http;
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(transferJson)
        {
            http::request_parser<http::string_body> body(std::move(parser));
            co_await http::async_read(stream, buffer, body);
            boost::system::error_code error;
            extra_data = json::parse(body.get().body(), error);
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }
    } // namespace request
    namespace
    {
        auto decode(const json::value& value) -> std::string
        {
            std::string encoded(value.as_string());
            std::ranges::replace(encoded, ' ', '+');
            auto decoded = utils::url::decodeBase64(encoded, true);
            if (!decoded || decoded->empty() || decoded->contains('\0'))
                throw std::invalid_argument("Invalid encoded field");
            return *decoded;
        }
        auto reply(core::http::Connection& connection, core::http::Config& config,
                   std::string status, std::string reason = {}) -> boost::cobalt::task<void>
        {
            json::object result{
                {"status", status}
            };
            if (!reason.empty())
                result["reason"] = reason;
            const auto body = json::serialize(result);
            co_await connection.staticBodyReply(http::status::ok, body, body.size(),
                                                "application/json", config);
        }
    } // namespace
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(downloadAndExtract)
        {
            const auto& body = std::any_cast<const json::value&>(extra_data);
            svc::ExtractionRequest input;
            std::int64_t id{};
            try
            {
                id = body.at("sessionID").as_int64();
                input.source_ = decode(body.at("URL"));
                const auto dest = decode(body.at("outPath"));
                input.destination_ = std::u8string(dest.begin(), dest.end());
                if (auto host = body.try_at("proxyHostName"))
                {
                    input.proxy_ = host->as_string();
                    const auto& port = body.at("proxyPort");
                    input.port_ = port.is_string() ? std::string(port.as_string())
                                                   : std::to_string(port.as_int64());
                }
            }
            catch (const std::exception&)
            {
                id = 0;
            }
            if (id <= 0)
                co_return co_await connection.errorReply(http::status::bad_request,
                                                         "Invalid transfer request", config);
            auto session = co_await svc::extractionSession(id, true);
            if (!session)
                co_return co_await reply(connection, config, "running");
            const boost::scope::scope_exit clear([&] { session->running_ = false; });
            std::string reason;
            try
            {
                co_await svc::downloadAndExtract(input, config, session);
            }
            catch (const utils::compression::InvalidArchive&)
            {
                reason = "Unsupported archive";
            }
            catch (const std::invalid_argument&)
            {
                reason = "Unsupported protocol";
            }
            catch (const boost::system::system_error& error)
            {
                const auto code = error.code();
                reason = (code == boost::asio::error::connection_reset ||
                          code == http::error::partial_message ||
                          code == boost::asio::ssl::error::stream_truncated)
                             ? "Connection aborted"
                             : "Not connected";
            }
            catch (const std::exception&)
            {
                reason = "Internal error";
            }
            if (session->stop_.stop_requested())
                co_return co_await reply(connection, config, "stop succeed");
            co_await reply(connection, config, reason.empty() ? "succeed" : "fail", reason);
        }
        NETDISK_CONTROLLER_RESPONSE(stopTransfer)
        {
            const auto& body = std::any_cast<const json::value&>(extra_data);
            auto id = body.try_at("sessionID");
            auto type = body.try_at("type");
            auto session = id && id->is_int64() && type && *type == "transferCompressedFiles"
                               ? co_await svc::extractionSession(id->as_int64(), false)
                               : nullptr;
            if (session && session->running_)
            {
                session->stop_.request_stop();
                co_return co_await reply(connection, config, "succeed");
            }
            co_await reply(connection, config, "fail", "Not connected");
        }
    } // namespace response
} // namespace netdisk::controller::http
