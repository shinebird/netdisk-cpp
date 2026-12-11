#pragma once

#include <filesystem>

namespace netdisk::service::http
{
    auto archiveNameLess(const std::filesystem::path& left, const std::filesystem::path& right)
        -> bool;
}
