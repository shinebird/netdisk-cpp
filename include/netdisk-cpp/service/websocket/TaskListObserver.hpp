#pragma once

#include "netdisk-cpp/service/generic/transfer/TaskListUpdate.hpp"
#include "netdisk-cpp/service/websocket/TaskObserver.hpp"

#include <set>
#include <stdexcept>

namespace netdisk::service::websocket
{
    struct TaskSequenceGap : std::runtime_error
    {
            using runtime_error::runtime_error;
    };

    class TaskListObserver final : public TaskConnection
    {
            std::uint64_t sequence_{};
            std::set<std::string> ids_;

        public:
            TaskListObserver(const boost::cobalt::executor& executor,
                             const client::ClientOptions& options)
                : TaskConnection(executor, options, 4U * 1024U * 1024U)
            {
            }
            auto subscribe(const std::string& token) -> boost::cobalt::task<void>;
            auto next() -> boost::cobalt::task<transfer::TaskListUpdate>;
    };
} // namespace netdisk::service::websocket
