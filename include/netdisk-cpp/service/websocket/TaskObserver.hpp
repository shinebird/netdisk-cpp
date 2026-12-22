#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <memory>
#include <string>

#include <boost/cobalt/task.hpp>
#include <boost/system/error_code.hpp>

namespace netdisk::service::websocket
{
    auto interrupted(const boost::system::error_code& ec) -> bool;

    class TaskObserver
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;

        public:
            TaskObserver(const boost::cobalt::executor& executor,
                         const client::ClientOptions& options);
            ~TaskObserver();
            auto subscribe(const std::string& token, const transfer::TaskSnapshot& task)
                -> boost::cobalt::task<void>;
            auto next() -> boost::cobalt::task<transfer::TaskSnapshot>;
            auto close() -> boost::cobalt::task<void>;
    };
} // namespace netdisk::service::websocket
