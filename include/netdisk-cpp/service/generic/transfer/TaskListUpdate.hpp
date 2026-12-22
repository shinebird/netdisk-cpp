#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

namespace netdisk::service::transfer
{
    using TaskView = std::vector<TaskSnapshot>;
    struct TaskListUpdate
    {
            bool snapshot_{};
            TaskView upsert_;
            std::vector<std::string> removed_;
            std::optional<std::vector<std::string>> order_;
    };

    auto taskChanges(const TaskView* previous, const TaskView& current) -> TaskListUpdate;
} // namespace netdisk::service::transfer
