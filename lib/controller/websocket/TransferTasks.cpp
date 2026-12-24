#include "netdisk-cpp/controller/websocket/TransferTasks.hpp"
#include "netdisk-cpp/core/websocket/Message.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerMonitor.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/Integrity.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"

#include <chrono>
#include <memory>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/cobalt/race.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::websocket
{
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace ws = beast::websocket;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;

    namespace
    {
        auto watchProgress(service::transfer::PreflightRegistry& sessions,
                           service::integrity::Registry* integrity,
                           service::runtime::ServerMonitor* monitor,
                           core::websocket::Socket& socket,
                           const core::websocket::Identity& identity, const std::string& id)
            -> cobalt::task<void>
        {
            using namespace std::chrono_literals;
            if (!sessions.subscribe(identity.owner_))
                co_return co_await socket.async_close(ws::close_code::try_again_later,
                                                      cobalt::use_op);
            boost::scope::scope_exit detach([&] { sessions.unsubscribe(identity.owner_); });
            auto read = [&]() -> cobalt::task<void>
            {
                beast::flat_buffer buffer;
                static_cast<void>(
                    co_await socket.async_read(buffer, asio::as_tuple(cobalt::use_op)));
            };
            auto write = [&]() -> cobalt::task<void>
            {
                asio::steady_timer timer(co_await cobalt::this_coro::executor);
                std::uint64_t sequence{};
                auto heartbeat = std::chrono::steady_clock::now();
                for (;;)
                {
                    if (identity.logout_.stop_requested() ||
                        std::chrono::system_clock::now() >= identity.expires_)
                        co_return;
                    std::uint64_t current{};
                    bool terminal{};
                    json::object message;
                    try
                    {
                        if (monitor)
                        {
                            auto p = monitor->snapshot(true);
                            current = p.sequence_;
                            if (current != sequence)
                            {
                                message["type"] = "serverStatus";
                                message["version"] = 1;
                                message["sequence"] = std::to_string(current);
                                message["status"] = service::http::status_wire::encode(p);
                            }
                        }
                        else if (integrity)
                        {
                            auto p = integrity->find(identity.owner_, id)->status();
                            current = p.sequence_;
                            terminal = p.terminal();
                            if (current != sequence)
                                message = service::http::integrity_wire::encode(p);
                        }
                        else
                        {
                            auto p = sessions.find(identity.owner_, id)->snapshot();
                            current = p.sequence_;
                            terminal = p.terminal();
                            if (current != sequence)
                                message = service::http::encodeProgress(p);
                        }
                    }
                    catch (const std::exception&)
                    {
                        co_return;
                    }
                    auto now = std::chrono::steady_clock::now();
                    if (current != sequence || now >= heartbeat)
                    {
                        if (current == sequence)
                            message["type"] = "heartbeat";
                        else
                        {
                            if (!monitor)
                                message["type"] = integrity ? "integrity" : "preflight";
                            sequence = current;
                        }
                        auto text = json::serialize(message);
                        auto [error, n] = co_await socket.async_write(
                            asio::buffer(text), asio::as_tuple(cobalt::use_op));
                        if (error || terminal)
                            co_return;
                        heartbeat = now + 10s;
                    }
                    timer.expires_after(500ms);
                    auto [error] = co_await timer.async_wait(asio::as_tuple(cobalt::use_op));
                    if (error)
                        co_return;
                }
            };
            co_await cobalt::left_race(read(), write());
        }
        auto validRequest(const json::value& value, const core::websocket::Identity& identity)
            -> bool
        {
            if (!value.is_object() || !value.as_object().contains("version") ||
                value.at("version") != 1 || !value.as_object().contains("action") ||
                (value.at("action") != "subscribe" && value.at("action") != "subscribePreflight" &&
                 value.at("action") != "subscribeIntegrity" &&
                 value.at("action") != "subscribeServerStatus"))
                return false;
            const bool monitor = value.at("action") == "subscribeServerStatus";
            if (monitor && !identity.administrator_)
                return false;
            const bool preflight = !monitor && value.at("action") != "subscribe";
            const auto key =
                value.at("action") == "subscribeIntegrity" ? "verificationId" : "preflightId";
            if (preflight && (!value.as_object().contains(key) || !value.at(key).is_string() ||
                              value.at(key).as_string().size() != 32))
                return false;
            // A ticket cookie may have been replaced by a concurrent login in another tab.
            if (!identity.browser_user_.empty())
                return value.as_object().size() == (preflight ? 4U : 3U) &&
                       value.as_object().contains("username") && value.at("username").is_string() &&
                       value.at("username").as_string() == identity.browser_user_;
            return value.as_object().size() == (preflight ? 3U : 2U);
        }
    } // namespace

    auto transferTasks(service::transfer::TransferTaskService* tasks,
                       core::websocket::Socket& socket, const core::websocket::Identity& identity)
        -> cobalt::task<void>
    {
        socket.text(true);
        socket.read_message_max(core::websocket::max_command_size);
        auto timeouts = ws::stream_base::timeout::suggested(beast::role_type::server);
        timeouts.idle_timeout = std::chrono::seconds(10);
        timeouts.keep_alive_pings = false;
        socket.set_option(timeouts);
        beast::flat_buffer buffer;
        auto [read_error, size] =
            co_await socket.async_read(buffer, asio::as_tuple(cobalt::use_op));
        if (read_error)
            co_return;
        boost::system::error_code ec;
        auto command = json::parse(beast::buffers_to_string(buffer.data()), ec);
        if (!socket.got_text() || ec || !validRequest(command, identity))
            co_return co_await socket.async_close(ws::close_code::policy_error, cobalt::use_op);
        socket.set_option(ws::stream_base::timeout::suggested(beast::role_type::server));
        if (command.at("action") == "subscribeServerStatus")
        {
            if (!tasks->monitor_)
                co_return co_await socket.async_close(ws::close_code::policy_error, cobalt::use_op);
            const std::string id;
            co_return co_await watchProgress(tasks->sessions_, nullptr, tasks->monitor_.get(),
                                             socket, identity, id);
        }
        if (command.at("action") != "subscribe")
        {
            const bool verify = command.at("action") == "subscribeIntegrity";
            const std::string id(command.at(verify ? "verificationId" : "preflightId").as_string());
            co_return co_await watchProgress(tasks->sessions_,
                                             verify ? &tasks->integrity_ : nullptr, nullptr, socket,
                                             identity, id);
        }
        auto subscription = co_await tasks->subscribe(identity.owner_);
        if (!subscription)
            co_return co_await socket.async_close(ws::close_code::try_again_later, cobalt::use_op);

        // A peer Close ends the subscription even if TLS teardown is still pending.
        socket.control_callback(
            [weak = std::weak_ptr(subscription)](ws::frame_type type, auto)
            {
                if (type == ws::frame_type::close)
                    if (auto client = weak.lock())
                        client->detach();
            });
        auto read = [&]() -> cobalt::task<void>
        {
            // Only one subscribe command per connection. Keep processing control frames.
            buffer.consume(buffer.size());
            // A normal peer close must not go through the HTTP exception logger.
            static_cast<void>(co_await socket.async_read(buffer, asio::as_tuple(cobalt::use_op)));
            subscription->detach();
        };
        auto write = [&]() -> cobalt::task<void>
        {
            service::transfer::SharedTaskView previous;
            std::uint64_t sequence{};
            for (;;)
            {
                auto current = co_await subscription->next();
                if (!current || identity.logout_.stop_requested() ||
                    std::chrono::system_clock::now() >= identity.expires_)
                    co_return;
                const bool same = previous && *previous == *current;
                auto message = same ? json::object{{"type", "heartbeat"}} :
                    service::http::taskListMessage(service::transfer::taskChanges(previous.get(), *current), sequence + 1);
                auto text = json::serialize(message);
                if (text.size() > 4U * 1024U * 1024U)
                    co_return co_await socket.async_close(ws::close_code::too_big, cobalt::use_op);
                auto [error, written] =
                    co_await socket.async_write(asio::buffer(text), asio::as_tuple(cobalt::use_op));
                if (error)
                    co_return;
                if (!same)
                    ++sequence;
                previous = std::move(current);
            }
        };
        co_await cobalt::left_race(read(), write());
    }
} // namespace netdisk::controller::websocket
