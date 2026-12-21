#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "netdisk-cpp/controller/websocket/Controller.hpp"
#include "netdisk-cpp/core/websocket/Message.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"
#include "netdisk-cpp/utils/RandomId.hpp"

#include <boost/asio/steady_timer.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/cobalt/race.hpp>
#include <boost/json.hpp>

namespace netdisk::controller::websocket
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;
    auto downloadAndExtract(service::transfer::TransferTaskService* tasks, bool sockjs,
                            core::http::WebsocketType& socket, std::int64_t owner)
        -> cobalt::task<void>
    {
        namespace svc = service::http;
        socket.text(true);
        socket.read_message_max(core::websocket::max_command_size);
        if (sockjs)
            co_await socket.async_write(asio::buffer(core::websocket::open_frame), cobalt::use_op);
        const auto id = utils::randomId(INT32_MAX);
        auto observed_id = id;
        std::string task_id;
        auto send = [&](json::object message) -> cobalt::task<void>
        {
            auto text = core::websocket::frame(message, sockjs);
            co_await socket.async_write(asio::buffer(text), cobalt::use_op);
        };
        co_await send({
            {"currentId", id}
        });
        auto read = [&]() -> cobalt::task<void>
        {
            boost::beast::flat_buffer buffer;
            for (;;)
            {
                co_await socket.async_read(buffer, cobalt::use_op);
                auto text = boost::beast::buffers_to_string(buffer.data());
                buffer.consume(buffer.size());
                auto resume = [&](const json::value& command) -> cobalt::task<void>
                {
                    if (auto selected = command.try_at("taskId");
                        tasks && selected && selected->is_string())
                    {
                        if (service::transfer::validTaskId(selected->as_string()))
                            task_id = selected->as_string();
                        co_return;
                    }
                    if (auto previous = command.try_at("id"); previous && previous->is_int64())
                        if (auto existing = co_await svc::transferSession(
                                svc::TransferKind::download, owner, previous->as_int64(), false))
                        {
                            task_id.clear();
                            observed_id = previous->as_int64();
                        }
                };
                boost::system::error_code error;
                core::websocket::Commands commands(text, sockjs, error);
                json::value command;
                while (commands.next(command, error))
                    co_await resume(command);
                if (error)
                    throw boost::system::system_error(error);
            }
        };
        auto write = [&]() -> cobalt::task<void>
        {
            asio::steady_timer timer(socket.get_executor());
            auto last = std::chrono::steady_clock::now();
            std::uint64_t previous{};
            unsigned idle{};
            for (;;)
            {
                timer.expires_after(std::chrono::milliseconds(250));
                co_await timer.async_wait(cobalt::use_op);
                if (!task_id.empty())
                {
                    auto update = co_await service::http::taskUpdate(
                        *tasks, owner, task_id, service::transfer::TaskKind::download_and_extract);
                    co_await send(std::move(update));
                    continue;
                }
                auto snapshot =
                    co_await svc::transferSnapshot(svc::TransferKind::download, owner, observed_id);
                auto file = snapshot.file_;
                auto total = snapshot.total_;
                if (!file)
                {
                    if (sockjs && ++idle == 100)
                    {
                        idle = 0;
                        co_await socket.async_write(asio::buffer(core::websocket::heartbeat_frame),
                                                    cobalt::use_op);
                    }
                    continue;
                }
                auto now = std::chrono::steady_clock::now();
                double seconds = std::chrono::duration<double>(now - last).count();
                co_await send({
                    {"currentFile", file->name_},
                    {"size", file->size_},
                    {"id", file->id_},
                    {"percent", file->size_ > 0
                                    ? static_cast<double>(file->written_.load()) / file->size_
                                    : 1.0},
                    {"speed", (total - std::min(total, previous)) / seconds}
                });
                last = now;
                previous = total;
            }
        };
        co_await cobalt::left_race(read(), write());
    }
} // namespace netdisk::controller::websocket
