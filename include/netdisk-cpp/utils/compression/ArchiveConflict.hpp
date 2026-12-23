#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace netdisk::utils::compression
{
    enum class ArchiveConflictPolicy : std::uint8_t
    {
        error,
        overwrite,
        skip,
        skip_identical,
        overwrite_if_different
    };

    constexpr auto archiveConflict(bool confirmed, bool skip = false) -> ArchiveConflictPolicy
    {
        if (confirmed && skip)
            throw std::invalid_argument("Cannot skip and overwrite existing files");
        return confirmed ? ArchiveConflictPolicy::overwrite
               : skip    ? ArchiveConflictPolicy::skip
                         : ArchiveConflictPolicy::error;
    }
    constexpr auto comparesExisting(ArchiveConflictPolicy policy) -> bool
    {
        using enum ArchiveConflictPolicy;
        return policy == skip_identical || policy == overwrite_if_different;
    }

    constexpr auto skipsExisting(ArchiveConflictPolicy policy) -> bool
    {
        return policy == ArchiveConflictPolicy::skip || comparesExisting(policy);
    }

    constexpr auto validConflictPolicy(ArchiveConflictPolicy policy, ArchiveLinks links) -> bool
    {
        return policy == ArchiveConflictPolicy::error ||
               policy == ArchiveConflictPolicy::overwrite ||
               (skipsExisting(policy) && links == ArchiveLinks::off);
    }

    constexpr auto comparisonName(ArchiveConflictPolicy policy) -> std::string_view
    {
        using enum ArchiveConflictPolicy;
        if (policy == skip_identical)
            return "skip-identical";
        if (policy == overwrite_if_different)
            return "overwrite-if-different";
        throw std::invalid_argument("Invalid comparison policy");
    }

    constexpr auto comparisonPolicy(std::string_view name) -> ArchiveConflictPolicy
    {
        using enum ArchiveConflictPolicy;
        if (name == "skip-identical")
            return skip_identical;
        if (name == "overwrite-if-different")
            return overwrite_if_different;
        throw std::invalid_argument("Invalid comparison policy");
    }

    constexpr auto comparisonError(std::string_view code) -> bool
    {
        return code == "DESTINATION_CONTENT_MISMATCH" || code == "DESTINATION_CHANGED" ||
               code == "DESTINATION_COMPARE_FAILED";
    }

    struct ArchiveCounts
    {
            std::uint64_t files_{}, bytes_{};
            auto operator==(const ArchiveCounts&) const -> bool = default;
            auto fits(std::uint64_t files, std::uint64_t bytes) const -> bool
            {
                return files_ <= files && bytes_ <= bytes && (files_ || !bytes_);
            }
    };

    constexpr auto supportsIncremental(std::string_view method) -> bool
    {
        return supportsLinks(method);
    }
    struct ArchiveDeltaStats
    {
            std::uint64_t patched_files_{};
            std::uint64_t reused_blocks_{};
            std::uint64_t reused_bytes_{};
            std::uint64_t literal_bytes_{};
            std::uint64_t signature_bytes_{};
            std::uint64_t instruction_bytes_{};
            std::uint64_t fallback_files_{};

            auto operator==(const ArchiveDeltaStats&) const -> bool = default;
    };
    struct ArchiveIncrementalStats
    {
            ArchiveCounts selected_, reused_, transferred_;
            std::uint64_t source_read_{}, destination_read_{};
            std::string plan_digest_;
            std::optional<ArchiveDeltaStats> delta_;
            auto operator==(const ArchiveIncrementalStats&) const -> bool = default;
            auto valid() const -> bool
            {
                return plan_digest_.size() == 32 && selected_.files_ <= 100000 &&
                       selected_.bytes_ <= (1ULL << 40) &&
                       reused_.fits(selected_.files_, selected_.bytes_) &&
                       transferred_.fits(selected_.files_, selected_.bytes_) &&
                       transferred_.files_ == selected_.files_ - reused_.files_ &&
                       transferred_.bytes_ == selected_.bytes_ - reused_.bytes_ &&
                       source_read_ >= reused_.bytes_ && destination_read_ >= reused_.bytes_ &&
                       (delta_ ? validDelta()
                               : source_read_ == destination_read_ &&
                                     source_read_ <= selected_.bytes_);
            }
            auto validDelta() const -> bool
            {
                const auto& d = *delta_;
                return d.patched_files_ <= transferred_.files_ &&
                       d.fallback_files_ <= transferred_.files_ - d.patched_files_ &&
                       d.reused_bytes_ <= transferred_.bytes_ &&
                       d.literal_bytes_ <= transferred_.bytes_ - d.reused_bytes_ &&
                       d.reused_blocks_ <= d.reused_bytes_ &&
                       d.reused_blocks_ >= d.patched_files_ &&
                       (d.patched_files_ != 0 || (!d.literal_bytes_ && !d.reused_bytes_)) &&
                       d.signature_bytes_ % 36 == 0 &&
                       d.signature_bytes_ <= transferred_.files_ * 65536 * 36 &&
                       d.instruction_bytes_ % 16 == 0 &&
                       d.instruction_bytes_ <= d.patched_files_ * (32 + 131072 * 16) &&
                       source_read_ <= 2 * selected_.bytes_ &&
                       destination_read_ <= selected_.bytes_ + transferred_.files_ * (64ULL << 30);
            }
    };
    struct ArchiveSkipStats
    {
            std::uint64_t files_{}, bytes_{};
            ArchiveConflictPolicy policy_ = ArchiveConflictPolicy::skip;
            ArchiveCounts created_, replaced_;
            auto operator==(const ArchiveSkipStats&) const -> bool = default;
            auto valid(std::uint64_t files, std::uint64_t bytes) const -> bool
            {
                if (!ArchiveCounts{files_, bytes_}.fits(files, bytes) ||
                    (files_ == files && bytes_ != bytes))
                    return false;
                if (!comparesExisting(policy_))
                    return policy_ == ArchiveConflictPolicy::skip && created_ == ArchiveCounts{} &&
                           replaced_ == ArchiveCounts{};
                return (policy_ != ArchiveConflictPolicy::skip_identical || !replaced_.files_) &&
                       created_.fits(files - files_, bytes - bytes_) &&
                       replaced_.fits(files - files_ - created_.files_,
                                      bytes - bytes_ - created_.bytes_) &&
                       replaced_.files_ == files - files_ - created_.files_ &&
                       replaced_.bytes_ == bytes - bytes_ - created_.bytes_;
            }
    };
} // namespace netdisk::utils::compression
