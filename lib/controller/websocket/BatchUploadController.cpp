#include "netdisk-cpp/controller/websocket/BatchUploadController.hpp"
#include "netdisk-cpp/core/websocket/Message.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"
#include "netdisk-cpp/service/http/TransferSession.hpp"
#include "netdisk-cpp/utils/RandomId.hpp"

#include <limits>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::websocket
{
    namespace
    {
        namespace asio = boost::asio;
        namespace beast = boost::beast;
        namespace cobalt = boost::cobalt;
        namespace json = boost::json;
        using Receipts = service::http::BatchUploadReceipts;
        using Id = Receipts::Id;
        constexpr auto heartbeat_interval = std::chrono::seconds(25);
        constexpr std::size_t mailbox_capacity = 256;

        constexpr auto java_id_mask = std::numeric_limits<std::int32_t>::max();

        auto fieldId(const json::value& value, std::string_view name) -> Id
        {
            const auto field = value.try_at(name);
            return field && field->is_int64() ? field->as_int64() : 0;
        }

        struct Mailbox final : Receipts::Subscriber
        {
                service::transfer::TransferTaskService* tasks_{};
                std::string task_id_;
                Id observed_{};
                Id owner_{};
                struct Receipt
                {
                        Id remote_{};
                        Id ordinal_{};
                };
                explicit Mailbox(const cobalt::executor& executor)
                    : queue_(executor, mailbox_capacity), stopped_(executor)
                {
                }

                void close() override
                {
                    queue_.close();
                    stopped_.close();
                }

                auto waitClosed() -> cobalt::task<void>
                {
                    static_cast<void>(
                        co_await stopped_.async_receive(asio::as_tuple(cobalt::use_op)));
                }

                void publish(Id session_id, Id ordinal) override
                {
                    if (!queue_.try_send(boost::system::error_code{},
                                         Receipt{.remote_ = session_id, .ordinal_ = ordinal}))
                    {
                        // A stalled subscriber must not block extraction or retain unbounded
                        // receipts.
                        close();
                    }
                }

                auto write(core::http::WebsocketType& socket, bool sockjs) -> cobalt::task<void>
                {
                    auto last = std::chrono::steady_clock::now();
                    auto last_heartbeat = last;
                    std::uint64_t bytes{};
                    for (;;)
                    {
                        auto [error, receipt] =
                            co_await queue_.async_receive(asio::as_tuple(cobalt::use_op));
                        if (error)
                        {
                            co_return;
                        }
                        std::string text(core::websocket::heartbeat_frame);
                        if (!task_id_.empty())
                        {
                            auto update = co_await service::http::taskUpdate(
                                *tasks_, owner_, task_id_,
                                service::transfer::TaskKind::batch_upload);
                            text = core::websocket::frame(update, sockjs);
                        }
                        else if (receipt.remote_ != 0)
                        {
                            const json::object message{
                                {  "remoteId",  receipt.remote_},
                                {"receivedId", receipt.ordinal_},
                            };
                            text = core::websocket::frame(message, sockjs);
                        }
                        else
                        {
                            auto now = std::chrono::steady_clock::now();
                            auto sample = co_await service::http::transferSnapshot(
                                service::http::TransferKind::upload, owner_, observed_);
                            if (sample.count_ >= 0)
                            {
                                json::object message{
                                    {"fileTotalNum", sample.count_},
                                    {"speed",
                                     (sample.total_ - std::min(bytes, sample.total_)) /
                                         std::chrono::duration<double>(now - last).count()}
                                };
                                if (auto file = sample.file_)
                                {
                                    message["currentFile"] = file->name_;
                                    message["size"] = file->size_;
                                    message["id"] = file->id_;
                                    message["percent"] =
                                        file->size_ ? static_cast<double>(file->written_.load()) /
                                                          file->size_
                                                    : 1.0;
                                }
                                if (sample.received_)
                                    message["receivedId"] = sample.received_;
                                bytes = sample.total_;
                                last = now;
                                text = core::websocket::frame(message, sockjs);
                            }
                            else if (now - last_heartbeat < heartbeat_interval || !sockjs)
                                continue;
                            last_heartbeat = now;
                        }
                        co_await socket.async_write(asio::buffer(text),
                                                    asio::redirect_error(cobalt::use_op, error));
                        if (error)
                        {
                            co_return;
                        }
                    }
                }

                auto heartbeat() -> cobalt::task<void>
                {
                    asio::steady_timer timer(queue_.get_executor());
                    for (;;)
                    {
                        timer.expires_after(std::chrono::milliseconds(500));
                        const auto [error] =
                            co_await timer.async_wait(asio::as_tuple(cobalt::use_op));
                        if (error)
                        {
                            co_return;
                        }
                        queue_.try_send(boost::system::error_code{}, Receipt{});
                    }
                }

            private:
                asio::experimental::concurrent_channel<void(boost::system::error_code, Receipt)>
                    queue_;
                asio::experimental::concurrent_channel<void(boost::system::error_code, bool)>
                    stopped_;
        };

        auto read(Receipts& receipts, core::http::WebsocketType& socket,
                  BatchUploadTransport transport, const std::shared_ptr<Mailbox>& mailbox, Id owner)
            -> cobalt::task<void>
        {
            auto handle = [&](const json::value& message) -> cobalt::task<void>
            {
                if (transport == BatchUploadTransport::forwarder)
                {
                    const auto remote = fieldId(message, "remoteId");
                    const auto ordinal = fieldId(message, "receivedId");
                    if (remote > 0 && ordinal > 0)
                    {
                        co_await receipts.publish(owner, remote, ordinal);
                    }
                }
                else if (auto selected = message.try_at("taskId");
                         mailbox->tasks_ && selected && selected->is_string())
                {
                    if (service::transfer::validTaskId(selected->as_string()))
                    {
                        mailbox->task_id_ = selected->as_string();
                        mailbox->publish(0, 0);
                    }
                }
                else if (const auto previous = fieldId(message, "id"); previous > 0)
                {
                    mailbox->task_id_.clear();
                    co_await receipts.resume(mailbox, previous);
                    if (co_await service::http::transferSession(service::http::TransferKind::upload,
                                                                owner, previous, false))
                        mailbox->observed_ = previous;
                }
            };
            beast::flat_buffer input;
            for (;;)
            {
                auto [error, size] =
                    co_await socket.async_read(input, asio::as_tuple(cobalt::use_op));
                if (error || !socket.got_text())
                {
                    co_return;
                }
                const auto text = beast::buffers_to_string(input.data());
                input.consume(size);
                core::websocket::Commands commands(text, transport == BatchUploadTransport::sockjs,
                                                   error);
                json::value command;
                while (commands.next(command, error))
                    co_await handle(command);
                if (error)
                    co_return;
            }
        }

    } // namespace

    auto batchUploadFiles(service::transfer::TransferTaskService* tasks,
                          std::shared_ptr<Receipts> receipts, BatchUploadTransport transport,
                          core::http::WebsocketType& socket, std::int64_t owner)
        -> cobalt::task<void>
    {
        socket.read_message_max(core::websocket::max_command_size);
        socket.text(true);
        const bool sockjs = transport == BatchUploadTransport::sockjs;
        if (sockjs)
        {
            co_await socket.async_write(asio::buffer(core::websocket::open_frame), cobalt::use_op);
        }
        // The original native Java relay casts its own currentId to a signed int.
        auto mailbox = transport == BatchUploadTransport::forwarder
                           ? nullptr
                           : std::make_shared<Mailbox>(socket.get_executor());
        const boost::scope::scope_exit cleanup(
            [&]() -> void
            {
                if (mailbox)
                {
                    receipts->detach(mailbox);
                }
            });
        const auto session_id =
            mailbox ? co_await receipts->attach(owner, mailbox) : utils::randomId(java_id_mask);
        if (mailbox)
        {
            mailbox->tasks_ = tasks;
            mailbox->owner_ = owner;
            mailbox->observed_ = session_id;
        }
        const json::object welcome{
            {"currentId", session_id},
        };
        const auto greeting = core::websocket::frame(welcome, sockjs);
        co_await socket.async_write(asio::buffer(greeting), cobalt::use_op);
        auto reader = read(*receipts, socket, transport, mailbox, owner);
        if (!mailbox)
        {
            co_return co_await reader;
        }
        {
            co_await cobalt::left_race(std::move(reader), mailbox->write(socket, sockjs),
                                       mailbox->heartbeat(), mailbox->waitClosed());
        }
    }

} // namespace netdisk::controller::websocket
