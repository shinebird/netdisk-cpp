#pragma once
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <optional>
#include <stdexcept>

namespace netdisk::utils::compression
{
    // The caller owns the inputs. A skipped child has an empty name.
    class ArchiveEnumeration
    {
            std::span<const ArchiveInput> inputs_;
            std::filesystem::recursive_directory_iterator it_;
            std::filesystem::path source_;
            bool active_{}, advance_{};

        public:
            explicit ArchiveEnumeration(std::span<const ArchiveInput> inputs) : inputs_(inputs) {}
            auto next() -> std::optional<ArchiveInput>;
    };
    auto existingArchiveRoot() noexcept -> const std::filesystem::path*;
    struct ArchiveFileInfo
    {
            std::uint64_t size_{};
            std::string identity_;
            bool multiple_{};
    };
    auto inspectArchiveFile(const ArchiveInput& input) -> ArchiveFileInfo;
    struct LinkError : std::invalid_argument
    {
            std::filesystem::path entry_;
            LinkError(const char* code, const std::filesystem::path& name)
                : std::invalid_argument(code), entry_(name)
            {
            }
    };
} // namespace netdisk::utils::compression
