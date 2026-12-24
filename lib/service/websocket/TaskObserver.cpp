#include "netdisk-cpp/service/websocket/TaskObserver.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/service/http/TaskClient.hpp"
#include "netdisk-cpp/service/websocket/Client.hpp"

#include <chrono>
#include <functional>
#include <stdexcept>
#include <stop_token>

#include <boost/asio/steady_timer.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/beast/websocket/error.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::websocket
{
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;

    auto interrupted(const boost::system::error_code& ec) -> bool
    {
        namespace asio = boost::asio;
        namespace wire = boost::beast::http;
        return ec == asio::error::connection_reset || ec == asio::error::eof ||
               ec == asio::error::connection_aborted || ec == asio::error::broken_pipe ||
               ec == asio::error::connection_refused || ec == asio::error::timed_out ||
               ec == asio::error::operation_aborted || ec == asio::error::host_unreachable ||
               ec == asio::error::network_unreachable || ec == asio::ssl::error::stream_truncated ||
               ec == wire::error::end_of_stream || ec == wire::error::partial_message ||
               ec == boost::beast::websocket::error::closed;
    }

    struct TaskConnection::Impl
    {
            const client::ClientOptions& options_;
            utils::ssl::ClientTLS tls_;
            std::stop_source stop_;
            std::stop_callback<std::function<void()>> cancel_;
            boost::asio::steady_timer deadline_;
            http::TransferConnection peer_;
            Client client_;

            Impl(const cobalt::executor& ex, const client::ClientOptions& options,
                 std::size_t limit)
                : options_(options), tls_(true, options.trust_),
                  cancel_(options.stop_, [stop = stop_]() mutable { stop.request_stop(); }),
                  deadline_(ex),
                  peer_(ex, tls_, boost::urls::parse_uri(options.server_).value().authority(),
                        stop_.get_token()),
                  client_(peer_.stream(), limit)
            {
            }

            void arm(std::chrono::seconds timeout)
            {
                deadline_.expires_after(timeout);
                deadline_.async_wait(
                    [stop = stop_](boost::system::error_code ec) mutable
                    {
                        if (!ec)
                            stop.request_stop();
                    });
            }
    };

    TaskConnection::TaskConnection(const cobalt::executor& ex, const client::ClientOptions& options,
                                   std::size_t limit)
        : impl_(std::make_unique<Impl>(ex, options, limit))
    {
    }

    TaskConnection::~TaskConnection() = default;

    auto TaskConnection::open(const std::string& token, std::string_view target)
        -> cobalt::task<void>
    {
        auto& x = *impl_;
        const auto authority = boost::urls::parse_uri(x.options_.server_).value().authority();
        x.arm(std::chrono::seconds(15));
        try
        {
            co_await x.peer_.connect(true, x.options_.outbound_);
        }
        catch (const std::runtime_error&)
        {
            // TransferConnection checks the stop token between resolve, connect and TLS.
            if (x.stop_.stop_requested() && !x.options_.stop_.stop_requested())
                throw boost::system::system_error(boost::asio::error::timed_out);
            throw;
        }
        co_await x.client_.open(authority.buffer(), target, x.options_.username_, token);
    }

    auto TaskConnection::send(const json::value& message) -> cobalt::task<void>
    {
        co_await impl_->client_.send(message);
    }

    auto TaskConnection::receive(std::chrono::seconds timeout) -> cobalt::task<json::value>
    {
        if (timeout.count())
            impl_->arm(timeout);
        auto message = co_await impl_->client_.receive();
        if (timeout.count())
            impl_->deadline_.cancel();
        co_return message;
    }

    auto TaskObserver::subscribe(const std::string& token, const transfer::TaskSnapshot& task)
        -> cobalt::task<void>
    {
        const auto target = task.kind_ == transfer::TaskKind::batch_upload
                                ? "/webSocket/batchUploadFiles/websocket"
                                : "/webSocket/downloadAndExtract/websocket";
        co_await open(token, target);
        auto greeting = co_await receive(std::chrono::seconds::zero());
        if (!greeting.is_object() || greeting.as_object().size() != 1 ||
            greeting.at("currentId").as_int64() <= 0)
            throw std::runtime_error("Invalid WebSocket greeting");
        json::value command = json::object{
            {"taskId", task.id_}
        };
        co_await send(command);
    }

    auto TaskObserver::next() -> cobalt::task<transfer::TaskSnapshot>
    {
        auto message = co_await receive(std::chrono::seconds(10));
        if (auto error = message.try_at("errorCode"); error && *error == "NOT_FOUND")
            throw transfer::TaskRefused("Task not found");
        co_return http::decodeTask(message);
    }

    auto TaskConnection::close() -> cobalt::task<void>
    {
        impl_->arm(std::chrono::seconds(2));
        co_await impl_->client_.close();
    }
} // namespace netdisk::service::websocket
