#pragma once
#include <string>

#include <boost/json.hpp>

namespace netdisk::core::websocket
{
    constexpr std::size_t max_command_size = 8192;
    constexpr std::string_view open_frame = "o";
    constexpr std::string_view heartbeat_frame = "h";
    auto frame(const boost::json::object&, bool sockjs) -> std::string;
    class Commands
    {
        public:
            Commands(std::string_view text, bool sockjs, boost::system::error_code& error);
            bool next(boost::json::value& command, boost::system::error_code& error);

        private:
            boost::json::value message_;
            bool sockjs_;
            std::size_t index_{};
    };
} // namespace netdisk::core::websocket
