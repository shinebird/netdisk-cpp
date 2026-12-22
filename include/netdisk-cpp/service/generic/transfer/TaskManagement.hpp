#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace netdisk::service::transfer
{
    inline constexpr std::size_t task_management_limit = 100;

    enum class TaskManagementAction : std::uint8_t
    {
        stop = 1,
        hide,
        show
    };
    enum class TaskManagementResult : std::uint8_t
    {
        stop_requested = 1,
        already_stopping,
        already_finished,
        hidden,
        already_hidden,
        restored,
        already_visible,
        not_found,
        stale_instance,
        invalid_state,
        busy
    };

    struct TaskReference
    {
            std::string id_, instance_id_;
            auto operator==(const TaskReference&) const -> bool = default;
    };
    struct TaskManagementRequest
    {
            TaskManagementAction action_{};
            std::vector<TaskReference> tasks_;
    };
    struct TaskManagementItem
    {
            TaskReference task_;
            TaskManagementResult result_{};
    };
    using TaskManagementResults = std::vector<TaskManagementItem>;
    auto managementName(TaskManagementResult result) -> std::string_view;
    auto actionName(TaskManagementAction action) -> std::string_view;
    auto validManagement(const TaskManagementRequest& request) -> bool;
} // namespace netdisk::service::transfer
