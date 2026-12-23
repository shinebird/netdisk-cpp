#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace netdisk::utils::filesystem
{
    enum class EntryKind : std::uint8_t
    {
        regular,
        directory,
        symbolic_link,
        reparse_point,
        other
    };

    struct LinkInfo
    {
            EntryKind kind_ = EntryKind::other;
            std::optional<std::uint64_t> hard_link_count_;
            std::optional<std::string> target_;
    };

    struct InspectedEntry
    {
            LinkInfo links_;
            std::optional<std::uint64_t> size_;
            std::int64_t modified_ms_{};
            std::optional<bool> same_file_;
    };

    auto entryKindName(EntryKind kind) -> std::string_view;
    auto parseEntryKind(std::string_view name) -> EntryKind;
    auto inspectEntry(const std::filesystem::path& path, bool detail = false,
                      const std::optional<std::filesystem::path>& compare = {}) -> InspectedEntry;

    // Hold the directory open for the lifetime of the enumeration. Never walk a link.
    class LinkDirectory
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;

        public:
            explicit LinkDirectory(const std::filesystem::path& path);
            ~LinkDirectory();
            auto next() -> std::filesystem::path;
            auto inspect(const std::filesystem::path& path) const -> InspectedEntry;
    };
} // namespace netdisk::utils::filesystem
