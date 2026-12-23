#pragma once

#include <optional>
#include <string>

#ifndef _WIN32
    #include <sys/stat.h>
#endif

namespace netdisk::utils::filesystem
{
    // Private to the filesystem and archive implementations. Never serialize these keys.
#ifdef _WIN32
    auto fileIdentity(void* handle) -> std::optional<std::string>;
#else
    auto fileIdentity(const struct stat& info) -> std::string;
#endif
} // namespace netdisk::utils::filesystem
