#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/core/http/Types.hpp"
#include "netdisk-cpp/utils/log/ExceptionReporter.hpp"
#include "netdisk-cpp/utils/url/Router.hpp"

#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::core::http
{
    class Server
    {
        public:
            using Executor = boost::asio::io_context::executor_type;
            Server(Executor executor, Config& config);
            Server(const Server&) = delete;
            auto operator=(const Server&) -> Server& = delete;
            Server(Server&& other) noexcept = delete;
            [[nodiscard]] auto getConfig() -> Config&;
            [[nodiscard]] auto getExecutor() -> boost::asio::io_context::executor_type
            {
                return executor_;
            }
            void initSSL(std::string_view chain = {}, std::string_view key = {});
            static constexpr std::uint64_t default_body_limit = 1024 * 1024;
            auto addRequestHandler(boost::beast::http::verb method, std::string_view pattern,
                                   RequestHandler&& handler,
                                   std::optional<std::uint64_t> body_limit = default_body_limit,
                                   bool pass_identity = false) -> void;
            auto addResponseHandler(boost::beast::http::verb method, std::string_view pattern,
                                    ResponseHandler&& handler) -> void;
            auto addStaticFileRequestHandler(std::string_view pattern, RequestHandler&& handler)
                -> void;
            auto addStaticFileResponseHandler(std::string_view pattern, ResponseHandler&& handler)
                -> void;
            using WebsocketHandler = core::websocket::Handler;
            void addWebsocketHandler(std::string_view pattern, WebsocketHandler handler);
            auto setAuthorizationHandler(AuthorizationHandler&& handler) -> void;
            auto setLogger(std::shared_ptr<spdlog::logger> logger) -> void;
            void prepare(boost::asio::ip::tcp::endpoint endpoint);
            void start(std::function<void(std::exception_ptr)> on_error);
            void requestStop(std::chrono::steady_clock::time_point deadline);

        private:
            struct Session;
            Executor executor_;
            Config& config_;
            boost::asio::strand<Executor> listener_;
            AcceptorType acceptor_;
            std::atomic_bool draining_{};
            // Only the listener strand changes membership.
            std::unordered_set<std::shared_ptr<Session>> sessions_;
            struct RequestRoute
            {
                    RequestHandler handler_;
                    std::optional<std::uint64_t> body_limit_;
                    bool pass_identity_{};
            };
            std::array<std::unique_ptr<boost::urls::router<RequestRoute>>,
                       std::to_underlying(boost::beast::http::verb::unlink) + 1>
                request_routers_;
            std::array<std::unique_ptr<boost::urls::router<ResponseHandler>>,
                       std::to_underlying(boost::beast::http::verb::unlink) + 1>
                response_routers_;
            boost::urls::router<RequestHandler> static_file_request_router_;
            boost::urls::router<ResponseHandler> static_file_response_router_;
            boost::urls::router<WebsocketHandler> websocket_router_;
            AuthorizationHandler authorization_handler_;
            boost::asio::ssl::context ssl_context_;
            std::shared_ptr<spdlog::logger> logger_;
            utils::log::ExceptionReporter exceptions_;
            std::atomic_uint64_t current_connection_id_ = 0;

            auto doListen() -> boost::cobalt::task<void>;
            auto doSession(std::shared_ptr<Session> session) -> boost::cobalt::task<void>;
            auto handleRequest(
                boost::beast::http::request_parser<boost::beast::http::empty_body>& parser,
                SSLSocketType& stream, boost::beast::flat_buffer& buffer,
                std::uint64_t connection_id, std::any& extra_data, std::int64_t user_id)
                -> boost::cobalt::task<Request>;
            auto handleStaticFileRequest(
                boost::beast::http::request_parser<boost::beast::http::empty_body>& parser,
                SSLSocketType& stream, boost::beast::flat_buffer& buffer,
                std::uint64_t connection_id, std::any& extra_data) -> boost::cobalt::task<Request>;
            auto handleResponse(Connection& connection, std::uint64_t connection_id,
                                std::any& extra_data) -> boost::cobalt::task<void>;
    };
} // namespace netdisk::core::http
