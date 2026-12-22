#pragma once

#include "netdisk-cpp/service/generic/transfer/TaskListUpdate.hpp"

#include <functional>
#include <memory>

#include <boost/asio/any_io_executor.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    using SharedTaskView = std::shared_ptr<const TaskView>;

    class TaskSubscription
    {
        public:
            virtual ~TaskSubscription() = default;
            virtual void detach() = 0;
            virtual auto next() -> boost::cobalt::task<SharedTaskView> = 0;
    };

    class TaskListObserver
    {
        public:
            // read runs on the task registry strand, including when a new listener joins.
            TaskListObserver(boost::asio::any_io_executor registry,
                             std::function<TaskView(std::int64_t)> read);
            auto subscribe(std::int64_t owner)
                -> boost::cobalt::task<std::shared_ptr<TaskSubscription>>;
            void changed(std::optional<std::int64_t> owner = {});

        private:
            struct Impl;
            std::shared_ptr<Impl> impl_;
    };
} // namespace netdisk::service::transfer
