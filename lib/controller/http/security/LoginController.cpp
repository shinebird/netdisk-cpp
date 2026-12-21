#include "netdisk-cpp/controller/http/security/LoginController.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/utils/Config.h"

#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
    #include "netdisk-cpp/repository/sqlite/UserRepository.hpp"
#endif

#include <optional>
#include <string>

#include <boost/beast/http/string_body.hpp>
#include <boost/json.hpp>

#include <spdlog/spdlog.h>

namespace netdisk::repository
{
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
    namespace impl = sqlite;
#endif
} // namespace netdisk::repository

namespace netdisk::controller::http::security
{
    namespace wire = boost::beast::http;
    namespace session = service::session;
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(logout)
        {
            wire::request_parser<wire::string_body> body(std::move(parser));
            co_await wire::async_read(stream, buffer, body);
            auto& req = body.get();
            const auto origin = req[wire::field::origin];
            if (req.target() == "/service/session/logout" && req.count("username") == 1 &&
                req.count("Token") == 1 && !req["username"].empty() && !req["Token"].empty() &&
                req.count(wire::field::host) == 1 && !req[wire::field::host].empty() &&
                req.count(wire::field::origin) <= 1 &&
                (!req.count(wire::field::origin) ||
                 boost::beast::iequals(origin, "https://" + std::string(req[wire::field::host]))) &&
                req.count(wire::field::content_type) == 1 &&
                boost::beast::iequals(req[wire::field::content_type], "application/json"))
            {
                boost::system::error_code ec;
                auto parsed = boost::json::parse(req.body(), ec);
                if (!ec && parsed.is_object())
                    extra_data = std::move(parsed);
            }
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(req));
        }

        NETDISK_CONTROLLER_REQUEST(login)
        {
            boost::beast::http::request_parser<boost::beast::http::string_body> new_parser{
                std::move(parser)};
            co_await boost::beast::http::async_read(stream, buffer, new_parser);

            const auto& body = new_parser.get().body();
            boost::system::error_code parse_error;
            const auto json_value = boost::json::parse(body, parse_error);
            const auto* user_name_value = findStringField(json_value, "username");
            const auto* password_value = findStringField(json_value, "password");
            if (parse_error || user_name_value == nullptr || password_value == nullptr)
            {
                co_return pro::make_proxy<core::http::proxy::Request>(std::move(new_parser.get()));
            }
            auto authenticate = [username = std::string(user_name_value->c_str()),
                                 password = std::string(password_value->c_str()),
                                 users = config.getUserAuthenticator(),
                                 database =
                                     config.getDatabaseConnection()] -> std::optional<std::string>
            {
                auto user = repository::impl::queryUserByUsername(username, database);
                if (user.getId() == data::User::invalid_id_)
                {
                    SPDLOG_LOGGER_INFO(spdlog::get("multi_logger"), "User login: Invalid id \"{}\"",
                                       user.getId());
                    return std::nullopt;
                }
                if (user.getPassword() != password)
                {
                    SPDLOG_LOGGER_INFO(spdlog::get("multi_logger"),
                                       "User login: Invalid password for user \"{}\"", username);
                    return std::nullopt;
                }
                return users->loginUser(user);
            };
            auto token = co_await core::work::run(config.workers(), core::work::WorkKind::login,
                                                  std::move(authenticate));
            if (token)
            {
                [&]() NO_INLINE -> void
                {
                    SPDLOG_LOGGER_INFO(spdlog::get("multi_logger"),
                                       "User login: \"{}\" logged in successful",
                                       user_name_value->c_str());
                }();
            }
            extra_data = std::move(token);
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(new_parser.get()));
        }
    } // namespace request

    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(logout)
        {
            using enum wire::status;
            auto status = bad_request;
            std::string body = R"({"logoutStatus":"fail"})";
            wire::fields fields;
            fields.set(wire::field::cache_control, "no-store");
            if (!config.sessions_)
                status = service_unavailable;
            else if (auto* json = std::any_cast<boost::json::value>(&extra_data))
            {
                const auto& object = json->as_object();
                const auto* scope = findStringField(*json, "scope");
                const auto* password = findStringField(*json, "password");
                if (object.empty() || (scope && *scope == "CURRENT" && object.size() == 1) ||
                    (scope && *scope == "ALL" && password && object.size() == 2))
                {
                    const std::string token(connection.getRequestProxy()->operator[]("Token"));
                    std::optional<std::string_view> secret;
                    if (password)
                        secret.emplace(password->data(), password->size());
                    const auto mode = password ? session::Scope::all : session::Scope::current;
                    try
                    {
                        auto result = co_await config.sessions_->logout(
                            connection.user_id_, token, mode, secret,
                            config.workers().drainToken());
                        if (result)
                        {
                            status = ok;
                            body = boost::json::serialize(boost::json::object{
                                {   "logoutStatus",                    "success"},
                                {          "scope", password ? "ALL" : "CURRENT"},
                                {"revokedSessions",                      *result}
                            });
                        }
                        else if (result.error() == session::Error::expired)
                            status = unauthorized;
                        else if (result.error() == session::Error::denied)
                            status = forbidden;
                    }
                    catch (const core::work::WorkException& e)
                    {
                        status = e.code() == core::work::WorkError::busy ? too_many_requests
                                                                         : service_unavailable;
                    }
                }
            }
            co_await connection.staticBodyReply(status, body, body.size(), "application/json",
                                                config, fields);
        }

        NETDISK_CONTROLLER_RESPONSE(login)
        {
            if (!extra_data.has_value())
            {
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         "Invalid login request", config);
            }
            const auto& token = std::any_cast<const std::optional<std::string>&>(extra_data);
            boost::json::object json_value{
                {"loginStatus", token ? "success" : "fail"}
            };
            if (token)
            {
                json_value.emplace("Token", *token);
            }
            const auto json_string = boost::json::serialize(json_value);
            co_return co_await connection.staticBodyReply(boost::beast::http::status::ok,
                                                          json_string, json_string.size(),
                                                          "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http::security
