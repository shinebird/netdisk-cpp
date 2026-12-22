#pragma once

#include "netdisk-cpp/service/generic/transfer/TaskManagement.hpp"

#include <optional>

namespace netdisk::service::transfer
{
    inline constexpr std::size_t task_name_points = 64;
    inline constexpr std::size_t task_name_bytes = 256;

    struct RenameTaskRequest
    {
            TaskReference task_;
            std::string display_name_;
            std::uint32_t expected_version_{};
    };

    auto normalizedTaskName(std::string_view text) -> std::optional<std::string>;
} // namespace netdisk::service::transfer
