#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace netdisk::service::transfer
{
    struct StorageEstimate
    {
            std::uint64_t planned_write_bytes_{};
            std::uint64_t largest_staging_bytes_{};
            std::uint64_t minimum_free_bytes_{};
            std::uint64_t conservative_free_bytes_{};
            std::uint64_t replaced_bytes_{};

            std::optional<std::uint64_t> available_bytes_;
            std::uint64_t growth_{}, credit_{};
            void stage(std::uint64_t size, std::uint64_t existing, bool reclaim);
    };
    struct DeltaEstimate
    {
            std::uint64_t logical_bytes_{};
            std::uint64_t reused_files_{};
            std::uint64_t reused_file_bytes_{};
            std::uint64_t patched_files_{};
            std::uint64_t reused_blocks_{};
            std::uint64_t reused_block_bytes_{};
            std::uint64_t literal_bytes_{};
            std::uint64_t full_transfer_files_{};
            std::uint64_t full_transfer_bytes_{};
            std::uint64_t fallback_files_{};
            std::uint64_t signature_bytes_{};
            std::uint64_t instruction_bytes_{};
            std::uint64_t encoded_metadata_bytes_{};
            std::uint64_t estimated_payload_bytes_{};
            std::uint64_t estimated_saving_bytes_{};
            std::uint64_t preflight_exchange_bytes_{};
            std::uint64_t source_read_bytes_{};
            std::uint64_t destination_read_bytes_{};
            std::uint64_t download_ranges_{};

            bool block_{};
            std::string reason_;
            std::map<std::string, std::uint64_t> reasons_;
            StorageEstimate storage_;
            std::vector<StorageEstimate> volumes_;
            void validate() const;
    };
    struct PreflightReport;
    class StoragePlanner
    {
            std::map<std::filesystem::path, StorageEstimate> volumes_;
            std::map<std::filesystem::path, std::filesystem::path> parents_;

        public:
            void stage(const std::filesystem::path& directory, std::uint64_t size,
                       std::uint64_t old, bool reclaim);
            void finish(DeltaEstimate& estimate);
    };
    void finishEstimate(PreflightReport&);
    auto inspectSpace(std::filesystem::path directory) -> std::optional<std::uint64_t>;
    void accumulate(std::uint64_t&, std::uint64_t);
} // namespace netdisk::service::transfer
