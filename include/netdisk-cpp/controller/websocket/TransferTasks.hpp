#pragma once

#include "netdisk-cpp/core/websocket/Session.hpp"

namespace netdisk::service::transfer
{
    class TransferTaskService;
}

namespace netdisk::controller::websocket
{
    auto transferTasks(service::transfer::TransferTaskService* tasks,
                       core::websocket::Socket& socket, const core::websocket::Identity& identity)
        -> boost::cobalt::task<void>;
} // namespace netdisk::controller::websocket
