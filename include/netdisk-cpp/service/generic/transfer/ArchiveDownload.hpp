#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace netdisk::service::transfer
{
    inline constexpr std::uint32_t archive_tree_version = 1;
    inline constexpr std::uint32_t archive_tree_selections = 10000;
    inline constexpr std::uint32_t archive_request_bytes = 1024U * 1024U;

    enum class ArchiveError
    {
        invalid,
        missing,
        denied,
        conflict,
        too_large,
        failed
    };
    class IncrementalPlan;
    struct ArchiveRequest
    {
            std::vector<std::string> paths_;
            std::string method_, codec_;
            std::optional<int> level_;
            std::optional<std::string> base_path_;
            utils::compression::ArchiveLinks links_{};
            std::shared_ptr<IncrementalPlan> incremental_;
    };
    struct ArchivePlan
    {
            std::vector<utils::compression::ArchiveInput> inputs_;
            const utils::compression::ArchiveProfile* profile_{};
            int level_{};
            bool links_{};
            std::string plan_digest_;
            bool relative_{};
            auto blockSize() const -> utils::compression::TarBlockSize;
    };
    auto archiveNameLess(const std::filesystem::path& left, const std::filesystem::path& right)
        -> bool;
    auto selectArchive(const ArchiveRequest& request) -> std::expected<ArchivePlan, ArchiveError>;
    auto linkedInputs(const ArchiveRequest& request, std::stop_token stop,
                      const utils::compression::ArchivePlanningObserver& observer = {})
        -> std::expected<std::vector<utils::compression::ArchiveInput>, ArchiveError>;
    auto treeInputs(const ArchiveRequest& request, std::stop_token stop)
        -> std::expected<std::vector<utils::compression::ArchiveInput>, ArchiveError>;
    auto prepareArchive(const ArchiveRequest& request, std::stop_token stop,
                        bool diagnostics = false,
                        const utils::compression::ArchivePlanningObserver& observer = {})
        -> std::expected<ArchivePlan, ArchiveError>;
    // The original browser route accepts an empty list and skips missing inputs.
    auto legacyArchiveInputs(const std::vector<std::filesystem::path>& paths, std::stop_token stop)
        -> std::expected<std::vector<utils::compression::ArchiveInput>, ArchiveError>;
} // namespace netdisk::service::transfer
