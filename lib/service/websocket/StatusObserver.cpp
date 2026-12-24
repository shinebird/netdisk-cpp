#include "netdisk-cpp/service/websocket/StatusObserver.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"

namespace netdisk::service::websocket
{
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;
    auto StatusObserver::subscribe(const std::string& token) -> cobalt::task<void>
    {
        co_await open(token, "/webSocket/transferTasks/websocket");
        json::value command = json::object{
            { "action", "subscribeServerStatus"},
            {"version",                       1}
        };
        co_await send(command);
    }
    auto StatusObserver::next() -> cobalt::task<runtime::ServerStatus>
    {
        auto message = co_await receive(std::chrono::seconds(12));
        auto status = http::status_wire::decode(message.at("status").as_object());
        if (message.at("type") != "serverStatus" || message.at("version") != 1 ||
            std::string_view(message.at("sequence").as_string()) !=
                std::to_string(status.sequence_))
            throw std::runtime_error("Invalid status message");
        co_return status;
    }
} // namespace netdisk::service::websocket
