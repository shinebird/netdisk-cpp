#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "netdisk-cpp/service/http/SendBatchUpload.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"

#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"
#include <charconv>

#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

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
        auto readProxy(const json::value& body, const core::http::Config& config)
            -> svc::TransferProxy
        {
            svc::TransferProxy result;
            if (config.tasks_)
                result.tls_hello_record_bytes_ = config.tasks_->hello_bytes_;
            if (auto value = body.try_at("tlsHelloRecordBytes"))
                result.tls_hello_record_bytes_ = value->to_number<unsigned>();
            utils::ssl::validateHelloLimit(result.tls_hello_record_bytes_);
            const auto host = body.try_at("proxyHostName");
            const auto type = body.try_at("proxyType");
            const auto user = body.try_at("proxyUsername");
            const auto password = body.try_at("proxyPassword");
            if (!host && !type && !user && !password && !body.try_at("proxyPort"))
                return result;
            if (!host || host->as_string().empty())
                throw std::invalid_argument("Missing proxy host");
            result.host_ = host->as_string();
            if (result.host_.find('\0') != std::string::npos)
                throw std::invalid_argument("Invalid proxy host");
            if (result.host_.starts_with('[') && result.host_.ends_with(']'))
                result.host_ = result.host_.substr(1, result.host_.size() - 2);
            if (result.host_.empty())
                throw std::invalid_argument("Invalid proxy host");
            if (!type || type->as_string() == "http")
                result.type_ = svc::ProxyType::http;
            else if (type->as_string() == "socks5")
                result.type_ = svc::ProxyType::socks5;
            else
                throw std::invalid_argument("Unknown proxy type");
            const auto& port = body.at("proxyPort");
            result.port_ =
                port.is_string() ? std::string(port.as_string()) : std::to_string(port.as_int64());
            std::uint16_t number{};
            const auto [end, ec] = std::from_chars(
                result.port_.data(), result.port_.data() + result.port_.size(), number);
            if (!number || ec != std::errc{} || end != result.port_.data() + result.port_.size())
                throw std::invalid_argument("Invalid proxy port");
            if (user || password)
            {
                if (result.type_ != svc::ProxyType::socks5 || !user || !password)
                    throw std::invalid_argument("Invalid proxy credentials");
                result.username_ = user->as_string();
                result.password_ = password->as_string();
                if (result.username_.empty() || result.username_.size() > 255 ||
                    result.password_.empty() || result.password_.size() > 255)
                    throw std::invalid_argument("Invalid proxy credentials");
            }
            return result;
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
                input.proxy_ = readProxy(body, config);
            }
            catch (const std::exception&)
            {
                id = 0;
            }
            if (id <= 0)
                co_return co_await connection.errorReply(http::status::bad_request,
                                                         "Invalid transfer request", config);
            auto session = co_await svc::transferSession(svc::TransferKind::download,
                                                         connection.user_id_, id, true);
            if (!session)
                co_return co_await reply(connection, config, "running");
            const boost::scope::scope_exit clear(
                [&]
                {
                    session->flow_ = {};
                    session->running_ = false;
                });
            if (input.source_.find("://") != std::string::npos)
                session->flow_ = svc::bodyFlow(config.workers(), connection.user_id_,
                                               service::transfer::Direction::receive);
            std::string reason;
            try
            {
                co_await svc::downloadAndExtract(input, config, session);
            }
            catch (const utils::compression::InvalidArchive&)
            {
                reason = "Unsupported archive";
            }
            catch (const svc::ProxyError& error)
            {
                reason = error.what();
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
        NETDISK_CONTROLLER_RESPONSE(loginUploadPeer)
        {
            const auto& body = std::any_cast<const json::value&>(extra_data);
            svc::TransferProxy proxy;
            std::string host, username, password;
            bool query_capabilities{};
            bool valid{};
            try
            {
                proxy = readProxy(body, config);
                host = body.at("host").as_string();
                username = body.at("username").as_string();
                password = body.at("password").as_string();
                query_capabilities = body.at("queryCapabilities").as_bool();
                valid = proxy.type_ != svc::ProxyType::direct || body.try_at("tlsHelloRecordBytes");
            }
            catch (const std::exception&)
            {
            }
            if (!valid)
                co_return co_await connection.errorReply(http::status::bad_request,
                                                         "Invalid proxy request", config);
            std::string result;
            std::string error;
            try
            {
                result = co_await svc::loginUploadPeer(std::move(host), std::move(username),
                                                       std::move(password), std::move(proxy),
                                                       query_capabilities, config);
            }
            catch (const svc::ProxyError& failure)
            {
                error = failure.what();
            }
            catch (const std::exception&)
            {
                error = "Unable to reach upload peer";
            }
            if (!error.empty())
                co_return co_await reply(connection, config, "fail", std::move(error));
            http::fields fields;
            fields.set(http::field::cache_control, "no-store");
            co_await connection.staticBodyReply(http::status::ok, result, result.size(),
                                                "application/json", config, fields);
        }

        NETDISK_CONTROLLER_RESPONSE(sendBatchUpload)
        {
            const auto& body = std::any_cast<const json::value&>(extra_data);
            svc::BatchUploadRequest input;
            std::int64_t id{};
            try
            {
                input.host_ = decode(body.at("host"));
                auto authority = boost::urls::parse_authority(input.host_);
                if (!authority || authority->has_userinfo() || authority->host().empty())
                    throw std::invalid_argument("Invalid host");
                input.username_ = decode(body.at("username"));
                input.token_ = decode(body.at("token"));
                if (input.username_.find_first_of("\r\n") != std::string::npos ||
                    input.token_.find_first_of("\r\n") != std::string::npos)
                    throw std::invalid_argument("Invalid credentials");
                decode(body.at("targetPath"));
                input.destination_ = body.at("targetPath").as_string();
                auto paths = json::parse(decode(body.at("sourcePath")));
                for (auto& item : paths.as_array())
                {
                    std::string path(item.as_string());
                    auto first = path.find_first_not_of(" \t\r\n\"'");
                    if (first == path.npos || path.contains('\0'))
                        throw std::invalid_argument("Empty path");
                    path = path.substr(first, path.find_last_not_of(" \t\r\n\"'") - first + 1);
                    input.paths_.emplace_back(std::u8string(path.begin(), path.end()));
                }
                if (input.paths_.empty())
                    throw std::invalid_argument("Missing sources");
                auto codec = body.try_at("codec");
                input.profile_ = utils::compression::findProfile(
                    body.at("method").as_string(),
                    codec ? std::string(codec->as_string()) : std::string{});
                auto& level = body.at("level");
                std::string number = level.is_string() ? std::string(level.as_string())
                                                       : std::to_string(level.as_int64());
                auto [end, ec] =
                    std::from_chars(number.data(), number.data() + number.size(), input.level_);
                if (ec != std::errc{} || end != number.data() + number.size())
                    throw std::invalid_argument("Invalid level");
                input.proxy_ = readProxy(body, config);
                id = body.at("sessionID").as_int64();
            }
            catch (const std::exception&)
            {
                id = 0;
            }
            if (id <= 0)
                co_return co_await connection.errorReply(http::status::bad_request,
                                                         "Invalid batch upload request", config);
            if (!input.profile_ || input.level_ < input.profile_->min_level_ ||
                input.level_ > input.profile_->max_level_)
                co_return co_await reply(connection, config, "fail", "Unsupported archive");
            auto session = co_await svc::transferSession(svc::TransferKind::upload,
                                                         connection.user_id_, id, true);
            if (!session)
                co_return co_await reply(connection, config, "running");
            const boost::scope::scope_exit clear(
                [&]
                {
                    session->flow_ = {};
                    session->running_ = false;
                });
            session->flow_ = svc::bodyFlow(config.workers(), connection.user_id_,
                                           service::transfer::Direction::send);
            std::string reason;
            try
            {
                co_await svc::sendBatchUpload(input, config, session);
            }
            catch (const boost::system::system_error&)
            {
                reason = "Not connected";
            }
            catch (const utils::compression::InvalidArchive&)
            {
                reason = "Unsupported archive";
            }
            catch (const std::runtime_error& error)
            {
                reason = error.what();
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
            auto session =
                id && id->is_int64() && id->as_int64() > 0 && type &&
                        (*type == "transferCompressedFiles" ||
                         *type == "batchUploadCompressedFiles")
                    ? co_await svc::transferSession(*type == "batchUploadCompressedFiles"
                                                        ? svc::TransferKind::upload
                                                        : svc::TransferKind::download,
                                                    connection.user_id_, id->as_int64(), false)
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
