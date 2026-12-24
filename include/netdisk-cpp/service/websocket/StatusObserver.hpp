#pragma once

#include "netdisk-cpp/service/generic/runtime/ServerStatus.hpp"
#include "netdisk-cpp/service/websocket/TaskObserver.hpp"

namespace netdisk::service::websocket
{
    class StatusObserver final : public TaskConnection
    {
        public:
            StatusObserver(const boost::cobalt::executor& executor,
                           const client::ClientOptions& options)
                : TaskConnection(executor, options, 65536)
            {
            }
            auto subscribe(const std::string& token) -> boost::cobalt::task<void>;
            auto next() -> boost::cobalt::task<runtime::ServerStatus>;
    };
} // namespace netdisk::service::websocket
