#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace netdisk::utils::filesystem
{
    struct UploadSnapshot
    {
            std::string identity_, stamp_;
            std::uint64_t size_{};
            auto version() const -> std::string { return identity_ + ":" + stamp_; }
    };
    auto uploadSnapshot(const std::filesystem::path& path, bool unique)
        -> std::optional<UploadSnapshot>;
    auto uploadDatabasePath() -> const std::filesystem::path&;
    auto protectedEntryName(const std::filesystem::path& path) -> bool;
    auto reservedUploadPath(const std::filesystem::path& path) -> bool;
} // namespace netdisk::utils::filesystem
