#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <chrono>
#include <memory>
#include <string>

#include <boost/cobalt/task.hpp>
#include <boost/json/fwd.hpp>
#include <boost/system/error_code.hpp>

namespace netdisk::service::websocket
{
    auto interrupted(const boost::system::error_code& ec) -> bool;

    class TaskConnection
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;

        protected:
            TaskConnection(const boost::cobalt::executor& executor,
                           const client::ClientOptions& options, std::size_t limit);
            ~TaskConnection();
            auto open(const std::string& token, std::string_view target)
                -> boost::cobalt::task<void>;
            auto send(const boost::json::value& message) -> boost::cobalt::task<void>;
            auto receive(std::chrono::seconds timeout) -> boost::cobalt::task<boost::json::value>;

        public:
            auto close() -> boost::cobalt::task<void>;
    };

    class TaskObserver final : public TaskConnection
    {
        public:
            TaskObserver(const boost::cobalt::executor& executor,
                         const client::ClientOptions& options)
                : TaskConnection(executor, options, 256U * 1024U)
            {
            }
            auto subscribe(const std::string& token, const transfer::TaskSnapshot& task)
                -> boost::cobalt::task<void>;
            auto next() -> boost::cobalt::task<transfer::TaskSnapshot>;
    };
} // namespace netdisk::service::websocket
