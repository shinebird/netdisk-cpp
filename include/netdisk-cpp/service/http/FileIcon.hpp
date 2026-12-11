#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

namespace netdisk::service::http
{
    auto getFileIcon(const std::filesystem::path& path, bool large)
        -> std::expected<std::string, std::error_code>;
}
