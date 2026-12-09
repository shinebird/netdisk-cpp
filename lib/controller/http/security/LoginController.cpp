#include "netdisk-cpp/controller/http/security/LoginController.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/core/http/Worker.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/jwt/JWT.hpp"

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
    namespace
    {
        struct Login
        {
                repository::User user_;
                std::string token_;
        };
    } // namespace

    namespace request
    {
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
                                 database = config.getDatabaseConnection()] -> std::optional<Login>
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
                auto token = utils::jwt::createUserToken(username);
                if (!token)
                {
                    return std::nullopt;
                }
                return Login{.user_ = std::move(user), .token_ = std::move(*token)};
            };
            auto login = co_await core::http::runOnWorker(config.getLoginExecutor(),
                                                          std::move(authenticate));
            std::optional<std::string> token;
            if (login)
            {
                config.getUserAuthenticator()->loginUser(login->user_, login->token_);
                [&]() NO_INLINE -> void
                {
                    SPDLOG_LOGGER_INFO(spdlog::get("multi_logger"),
                                       "User login: \"{}\" logged in successful",
                                       user_name_value->c_str());
                }();
                token = std::move(login->token_);
            }
            extra_data = std::move(token);
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(new_parser.get()));
        }
    } // namespace request

    namespace response
    {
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
