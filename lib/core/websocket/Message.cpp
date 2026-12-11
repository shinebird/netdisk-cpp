#include "netdisk-cpp/core/websocket/Message.hpp"

namespace netdisk::core::websocket
{
    namespace json = boost::json;
    auto frame(const json::object& message, bool sockjs) -> std::string
    {
        auto text = json::serialize(message);
        if (sockjs)
            return "a" + json::serialize(json::array{text});
        return text;
    }
    Commands::Commands(std::string_view text, bool sockjs, boost::system::error_code& error)
        : message_(json::parse(text, error)), sockjs_(sockjs)
    {
        if (!error && sockjs && !message_.is_array())
            error = json::error::not_array;
    }
    bool Commands::next(json::value& command, boost::system::error_code& error)
    {
        if (error)
            return false;
        if (!sockjs_)
        {
            if (index_ != 0)
                return false;
            ++index_;
            command = std::move(message_);
            return true;
        }
        const auto& items = message_.as_array();
        if (index_ == items.size())
            return false;
        const auto* text = items[index_++].if_string();
        if (!text)
        {
            error = json::error::not_string;
            return false;
        }
        command = json::parse(*text, error);
        return !error;
    }
} // namespace netdisk::core::websocket
