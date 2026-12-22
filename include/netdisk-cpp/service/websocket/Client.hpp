#pragma once

#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string_view>

#include <boost/cobalt/task.hpp>
#include <boost/json/value.hpp>

namespace netdisk::service::websocket
{
    struct UpgradeUnavailable : std::runtime_error
    {
            using std::runtime_error::runtime_error;
    };

    // The transfer connection owns the TLS stream and its cancellation callback.
    class Client
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;

        public:
            Client(utils::ssl::ClientTLS::Stream& stream, std::size_t limit);
            ~Client();
            auto open(std::string_view host, std::string_view target, std::string_view username,
                      std::string_view token) -> boost::cobalt::task<void>;
            auto send(const boost::json::value& command) -> boost::cobalt::task<void>;
            auto receive() -> boost::cobalt::task<boost::json::value>;
            auto close() -> boost::cobalt::task<void>;
    };
} // namespace netdisk::service::websocket
