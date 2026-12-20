#pragma once

#include <filesystem>

namespace netdisk::utils::filesystem
{
    auto uploadDatabasePath() -> const std::filesystem::path&;
    auto reservedUploadPath(const std::filesystem::path& path) -> bool;
} // namespace netdisk::utils::filesystem
