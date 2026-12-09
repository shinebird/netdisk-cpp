#include "netdisk-cpp/core/http/Server.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/log/Logger.hpp"
#include "netdisk-cpp/utils/log/formatter/boost/stacktrace/stacktrace.hpp"
#include "netdisk-cpp/utils/ssl/SSL.hpp"
#include "netdisk-cpp/utils/url/Matches.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/cobalt.hpp>
#include <boost/stacktrace/stacktrace.hpp>
#include <boost/stacktrace/this_thread.hpp>
#include <boost/url.hpp>

#include <proxy/v4/proxy.h>

#include <spdlog/spdlog.h>

namespace netdisk::core::http
{
    namespace
    {
        namespace beast_http = boost::beast::http;

        auto isDisconnect(boost::system::error_code error_code) -> bool
        {
            return error_code == beast_http::error::end_of_stream ||
                   error_code == beast_http::error::partial_message ||
                   error_code == boost::asio::error::eof ||
                   error_code == boost::asio::error::connection_reset ||
                   error_code == boost::asio::error::connection_aborted ||
                   error_code == boost::asio::error::broken_pipe ||
                   error_code == boost::asio::error::operation_aborted ||
                   error_code == boost::asio::ssl::error::stream_truncated;
        }

        auto requestErrorStatus(boost::system::error_code error_code) -> beast_http::status
        {
            using enum beast_http::error;
            if (error_code.category() != make_error_code(bad_method).category())
            {
                return beast_http::status::internal_server_error;
            }
            if (error_code == header_limit || error_code == header_field_name_too_large ||
                error_code == header_field_value_too_large)
            {
                return beast_http::status::request_header_fields_too_large;
            }
            if (error_code == body_limit)
            {
                return beast_http::status::payload_too_large;
            }
            constexpr std::array malformed{bad_method,
                                           bad_target,
                                           bad_version,
                                           bad_line_ending,
                                           bad_field,
                                           bad_value,
                                           bad_content_length,
                                           multiple_content_length,
                                           bad_transfer_encoding,
                                           bad_chunk,
                                           bad_chunk_extension,
                                           bad_obs_fold};
            return std::ranges::contains(malformed,
                                         static_cast<beast_http::error>(error_code.value()))
                       ? beast_http::status::bad_request
                       : beast_http::status::internal_server_error;
        }

        void logFailure(const std::shared_ptr<spdlog::logger>& logger, std::string_view stage,
                        const std::exception_ptr& failure)
        {
            try
            {
                std::rethrow_exception(failure);
            }
            catch (const std::exception& error)
            {
                SPDLOG_LOGGER_ERROR(logger, "{}: {}\n{}", stage, error.what(),
                                    boost::stacktrace::stacktrace::from_current_exception());
            }
            catch (...)
            {
                SPDLOG_LOGGER_ERROR(logger, "{}: unknown exception", stage);
            }
        }

        // The request parser and its proxy may already have been moved when a handler fails.
        auto writeError(SSLSocketType& stream, unsigned version, beast_http::verb method,
                        beast_http::status status) -> boost::cobalt::task<void>
        {
            beast_http::response<beast_http::string_body> response{status, version};
            response.keep_alive(false);
            response.set(beast_http::field::content_type, "text/plain");
            const auto reason = response.reason();
            response.content_length(reason.size());
            if (method != beast_http::verb::head)
            {
                response.body().assign(reason.data(), reason.size());
            }
            boost::system::error_code error_code;
            co_await beast_http::async_write(
                stream, response, boost::asio::redirect_error(boost::cobalt::use_op, error_code));
            if (error_code && !isDisconnect(error_code))
            {
                throw boost::system::system_error(error_code);
            }
        }
    } // namespace

    Server::Server(std::uint16_t port, std::uint64_t num_threads,
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE

                   repository::database::sqlite::Connection* database_connection,
#endif
                   controller::security::UserAuthenticator* user_authenticator_,
                   controller::http::security::AuthorizationManager* authorization_manager,
                   bool tls_verify_peer)
        : io_context_(num_threads),
          config_(port, num_threads,
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE

                  database_connection,
#endif
                  user_authenticator_, authorization_manager, tls_verify_peer),
          ssl_context_(boost::asio::ssl::context::tlsv13)
    {
        for (auto& item : request_routers_)
        {
            item = std::make_unique<boost::urls::router<RequestRoute>>();
        }
        for (auto& item : response_routers_)
        {
            item = std::make_unique<boost::urls::router<ResponseHandler>>();
        }
    }

    auto Server::getConfig() -> Config& { return config_; }

    auto Server::initSSL() -> void { utils::ssl::configureSSLContext(ssl_context_); }

    auto Server::addRequestHandler(boost::beast::http::verb method, std::string_view pattern,
                                   RequestHandler&& handler,
                                   std::optional<std::uint64_t> body_limit) -> void
    {
        request_routers_[std::to_underlying(method)]->insert(
            pattern, RequestRoute{.handler_ = std::move(handler), .body_limit_ = body_limit});
    }

    auto Server::addResponseHandler(boost::beast::http::verb method, std::string_view pattern,
                                    ResponseHandler&& handler) -> void
    {
        response_routers_[std::to_underlying(method)]->insert(pattern, std::move(handler));
    }

    auto Server::addStaticFileRequestHandler(std::string_view pattern, RequestHandler&& handler)
        -> void
    {
        static_file_request_router_.insert(pattern, std::move(handler));
    }

    auto Server::addStaticFileResponseHandler(std::string_view pattern, ResponseHandler&& handler)
        -> void
    {
        static_file_response_router_.insert(pattern, std::move(handler));
    }

    auto Server::setAuthorizationHandler(AuthorizationHandler&& handler) -> void
    {
        authorization_handler_ = std::move(handler);
    }

    void Server::addWebsocketHandler(std::string_view pattern, WebsocketHandler handler)
    {
        websocket_router_.insert(pattern, std::move(handler));
    }

    auto Server::setLogger(std::shared_ptr<spdlog::logger> logger) -> void
    {
        this->logger_ = std::move(logger);
    }

    auto Server::run(boost::asio::ip::address listen_address) -> void
    {
        std::exception_ptr listen_failure;
        boost::cobalt::spawn(
            io_context_,
            doListen(boost::asio::ip::tcp::endpoint{listen_address, config_.getPort()}),
            [this, &listen_failure](std::exception_ptr failure) -> void
            {
                if (failure)
                {
                    listen_failure = std::move(failure);
                    io_context_.stop();
                }
            });

        // Run the I/O service on the requested number of threads
        boost::stacktrace::this_thread::set_capture_stacktraces_at_throw(true);
        std::vector<std::jthread> threads;
        threads.reserve(config_.getNumThreads() - 1);
        for (auto i = config_.getNumThreads() - 1; i > 0; --i)
        {
            threads.emplace_back(
                [&]
                {
                    boost::stacktrace::this_thread::set_capture_stacktraces_at_throw(true);
                    io_context_.run();
                });
        }
        io_context_.run();
        threads.clear(); // Join workers before reading the completion result.
        if (listen_failure)
        {
            std::rethrow_exception(listen_failure);
        }
    }

    auto Server::doListen(boost::asio::ip::tcp::endpoint endpoint) -> boost::cobalt::task<void>
    {
        auto executor = co_await boost::cobalt::this_coro::executor;
        auto acceptor = AcceptorType{executor, endpoint};

        for (;;)
        {
            boost::system::error_code error_code;
            const boost::cobalt::executor session_executor = boost::asio::make_strand(executor);
            SocketType socket{session_executor};
            co_await acceptor.async_accept(
                socket, boost::asio::redirect_error(boost::cobalt::use_op, error_code));
            if (error_code == boost::asio::error::connection_aborted)
            {
                continue;
            }
            if (error_code)
            {
                throw boost::system::system_error(error_code);
            }
            boost::cobalt::spawn(session_executor,
                                 doSession(SSLSocketType(std::move(socket), ssl_context_)),
                                 [this](const std::exception_ptr& failure) -> void
                                 {
                                     if (failure)
                                     {
                                         logFailure(logger_, "HTTP session", failure);
                                     }
                                 });
        }
    }

    auto Server::doSession(SSLSocketType stream) -> boost::cobalt::task<void>
    {
        namespace http = boost::beast::http;
        boost::system::error_code handshake_error;
        co_await stream.async_handshake(
            boost::asio::ssl::stream_base::server,
            boost::asio::redirect_error(boost::cobalt::use_op, handshake_error));
        if (handshake_error)
        {
            if (!isDisconnect(handshake_error))
            {
                [&]() NO_INLINE -> void
                { SPDLOG_LOGGER_WARN(logger_, "TLS handshake: {}", handshake_error.message()); }();
            }
            co_return;
        }

        boost::beast::flat_buffer buffer;
        for (;;)
        {
            Connection connection(stream);
            constexpr unsigned http_1_1 = 11;
            unsigned version = http_1_1;
            auto method = http::verb::unknown;
            auto status = http::status::internal_server_error;
            bool reading_request = true;
            bool upgrading = false;
            try
            {
                http::request_parser<http::empty_body> header_parser;
                // Content-Length is checked at end-of-header. Select the body limit after routing.
                header_parser.body_limit(boost::none);
                boost::system::error_code error_code;
                co_await http::async_read_header(
                    stream, buffer, header_parser,
                    boost::asio::redirect_error(boost::cobalt::use_op, error_code));
                version = header_parser.get().version();
                method = header_parser.get().method();
                if (isDisconnect(error_code))
                {
                    co_return;
                }
                if (error_code)
                {
                    throw boost::system::system_error(error_code);
                }
                auto request_view = pro::make_proxy_view<proxy::Request>(header_parser.get());
                const auto target = request_view->target();
                if (!boost::urls::parse_relative_ref(target))
                {
                    throw boost::system::system_error(http::error::bad_target);
                }
                [&]() NO_INLINE -> void
                {
                    SPDLOG_LOGGER_INFO(logger_, "Processing {}",
                                       target.substr(0, target.find('?')));
                }();
                if (!authorization_handler_(request_view, config_))
                {
                    header_parser.get().keep_alive(false);
                    connection.setRequestProxy(
                        pro::make_proxy<proxy::Request>(std::move(header_parser.get())));
                    constexpr std::string_view msg = "401 Unauthorized";
                    co_await connection.staticBodyReply(http::status::unauthorized, msg, msg.size(),
                                                        "text/plain", config_);
                    co_return;
                }
                if (boost::beast::websocket::is_upgrade(header_parser.get()))
                {
                    boost::urls::matches match;
                    if (const auto* handler = websocket_router_.find(
                            boost::urls::url_view(target).encoded_segments(), match))
                    {
                        // Clients must wait for the 101 before sending frames.
                        if (!header_parser.is_done() || buffer.size() != 0)
                        {
                            throw boost::system::system_error(http::error::bad_value);
                        }
                        // Beast owns the handshake response, including handshake failures.
                        upgrading = true;
                        WebsocketType socket(std::move(stream));
                        socket.set_option(boost::beast::websocket::stream_base::timeout::suggested(
                            boost::beast::role_type::server));
                        co_await socket.async_accept(
                            header_parser.get(),
                            boost::asio::redirect_error(boost::cobalt::use_op, error_code));
                        if (!error_code)
                        {
                            co_await (*handler)(socket);
                        }
                        co_return;
                    }
                }
                const auto connection_id = current_connection_id_.fetch_add(1);
                const auto keep_alive = header_parser.keep_alive();
                std::any extra_data;
                auto request = co_await handleRequest(header_parser, stream, buffer, connection_id,
                                                      extra_data);
                connection.setRequestProxy(std::move(request));
                reading_request = false;
                co_await handleResponse(connection, connection_id, extra_data);
                if (!keep_alive || !stream.lowest_layer().is_open())
                {
                    co_return;
                }
                continue;
            }
            catch (const boost::system::system_error& error)
            {
                if (isDisconnect(error.code()) && (reading_request || connection.responseStarted()))
                {
                    co_return;
                }
                if (reading_request)
                {
                    status = requestErrorStatus(error.code());
                }
                if (status == http::status::internal_server_error)
                {
                    logFailure(logger_, "HTTP request", std::current_exception());
                }
            }
            catch (...)
            {
                logFailure(logger_, "HTTP request", std::current_exception());
            }
            if (!upgrading && !connection.responseStarted() && stream.lowest_layer().is_open())
            {
                co_await writeError(stream, version, method, status);
            }
            co_return;
        }
    }

    auto Server::handleRequest(
        boost::beast::http::request_parser<boost::beast::http::empty_body>& parser,
        SSLSocketType& stream, boost::beast::flat_buffer& buffer, std::uint64_t connection_id,
        std::any& extra_data) -> boost::cobalt::task<Request>
    {
        auto& request_headers = parser.get();
        const auto target = request_headers.target();
        const auto method = request_headers.method();
        boost::urls::matches url_match;
        boost::urls::url url = *boost::urls::parse_relative_ref(target);
        const auto* route = request_routers_.at(static_cast<std::size_t>(method))
                                ->find(url.remove_query().encoded_segments(), url_match);
        if (const auto limit = route != nullptr ? route->body_limit_ : default_body_limit)
        {
            if (parser.content_length().value_or(std::uint64_t{0}) > *limit)
            {
                throw boost::system::system_error(boost::beast::http::error::body_limit);
            }
            parser.body_limit(*limit);
        }
        if (route != nullptr)
        {
            co_return co_await route->handler_(parser, stream, buffer, url_match, config_,
                                               connection_id, extra_data);
        }
        // If there's no suitable handler, try finding suitable static-file handler
        co_return co_await handleStaticFileRequest(parser, stream, buffer, connection_id,
                                                   extra_data);
    }

    auto Server::handleStaticFileRequest(
        boost::beast::http::request_parser<boost::beast::http::empty_body>& parser,
        SSLSocketType& stream, boost::beast::flat_buffer& buffer, std::uint64_t connection_id,
        std::any& extra_data) -> boost::cobalt::task<Request>
    {
        auto& request_headers = parser.get();
        const auto target = request_headers.target();
        boost::urls::matches url_match;
        boost::urls::url url = *boost::urls::parse_relative_ref(target);
        if (const auto* handler =
                static_file_request_router_.find(url.remove_query().encoded_segments(), url_match))
        {
            co_return co_await (*handler)(parser, stream, buffer, url_match, config_, connection_id,
                                          extra_data);
        }
        // Do nothing if there's no suitable handler
        co_return pro::make_proxy<proxy::Request>(std::move(parser.get()));
    }

    auto Server::handleResponse(Connection& connection, std::uint64_t connection_id,
                                std::any& extra_data) -> boost::cobalt::task<void>
    {
        const auto target = connection.getRequestProxy()->target();
        const auto method = connection.getRequestProxy()->method();
        boost::urls::matches url_match;
        boost::urls::url url = *boost::urls::parse_relative_ref(target);
        if (method == boost::beast::http::verb::options)
        {
            co_return co_await connection.optionsReply(config_);
        }
        if (const auto* handler = response_routers_[std::to_underlying(method)]->find(
                url.remove_query().encoded_segments(), url_match))
        {
            co_return co_await (*handler)(connection, url_match, config_, connection_id,
                                          extra_data);
        }
        if (method == boost::beast::http::verb::get)
        {
            const auto* handler =
                static_file_response_router_.find(url.remove_query().encoded_segments(), url_match);
            if (handler != nullptr)
            {
                co_return co_await (*handler)(connection, url_match, config_, connection_id,
                                              extra_data);
            }
        }
        [&]() NO_INLINE -> void
        {
            SPDLOG_LOGGER_INFO(logger_, "HTTP 404 (Not Found): [{}] {}",
                               boost::beast::http::to_string(method), target);
        }();
        co_return co_await connection.errorReply(boost::beast::http::status::not_found,
                                                 "No such page", config_);
    }
} // namespace netdisk::core::http
