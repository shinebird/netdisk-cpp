#include "netdisk-cpp/service/websocket/TaskListObserver.hpp"
#include "netdisk-cpp/service/http/TaskClient.hpp"

#include <stdexcept>

#include <boost/json.hpp>

namespace netdisk::service::websocket
{
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;

    auto TaskListObserver::subscribe(const std::string& token) -> cobalt::task<void>
    {
        co_await open(token, "/webSocket/transferTasks/websocket");
        json::value command = json::object{
            { "action", "subscribe"},
            {"version",           1}
        };
        co_await send(command);
    }

    auto TaskListObserver::next() -> cobalt::task<transfer::TaskListUpdate>
    {
        for (;;)
        {
            auto message = co_await receive(std::chrono::seconds(30));
            const auto& type = message.at("type").as_string();
            if (sequence_ && type == "heartbeat")
                continue;
            const bool first = !sequence_;
            if (type != (first ? "snapshot" : "delta") || (first && message.at("version") != 1))
                throw std::runtime_error("Invalid task list message");
            const auto& sequence = message.at("sequence").as_string();
            if (sequence.empty() || sequence.front() == '0' ||
                sequence.find_first_not_of("0123456789") != json::string::npos)
                throw std::runtime_error("Invalid task list sequence");
            if (sequence != std::to_string(sequence_ + 1))
                throw TaskSequenceGap("Task list updates out of sequence");
            transfer::TaskListUpdate update;
            update.snapshot_ = first;
            std::set<std::string> changed;
            bool membership{};
            for (const auto& row : message.at(first ? "tasks" : "upsert").as_array())
            {
                auto& item = update.upsert_.emplace_back(http::decodeTask(row));
                if (!transfer::validTaskId(item.id_) || item.created_ <= 0 ||
                    !changed.insert(item.id_).second)
                    throw std::runtime_error("Invalid task list item");
                membership |= ids_.insert(item.id_).second;
            }
            if (!first)
            {
                for (const auto& value : message.at("removed").as_array())
                {
                    std::string id(value.as_string());
                    if (changed.contains(id) || !ids_.erase(id))
                        throw std::runtime_error("Invalid task removal");
                    update.removed_.push_back(std::move(id));
                    membership = true;
                }
                if (membership || message.try_at("order"))
                {
                    auto& order = update.order_.emplace();
                    for (const auto& value : message.at("order").as_array())
                        order.emplace_back(value.as_string());
                    if (order.size() != ids_.size() ||
                        std::set<std::string>(order.begin(), order.end()) != ids_)
                        throw std::runtime_error("Invalid task order");
                }
            }
            ++sequence_;
            co_return update;
        }
    }
} // namespace netdisk::service::websocket
