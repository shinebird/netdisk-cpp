#pragma once

#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace netdisk::repository
{
    struct ArchiveReceipt
    {
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string digest_;
            std::optional<utils::compression::ArchiveLinkStats> links_;
            std::optional<utils::compression::ArchiveSkipStats> skipped_;
            // Local commit expectation only, not a claim made by a remote receiver.
            bool allow_copy_{};
            utils::compression::ArchiveConflictPolicy expected_policy_{};
            std::optional<utils::compression::ArchiveIncrementalStats> incremental_;
            auto matches(const ArchiveReceipt& actual) const -> bool
            {
                if (incremental_ != actual.incremental_ ||
                    (incremental_ &&
                     (!incremental_->valid() || incremental_->transferred_.files_ != files_ ||
                      incremental_->transferred_.bytes_ != extracted_size_)))
                    return false;
                if (archive_size_ != actual.archive_size_ ||
                    extracted_size_ != actual.extracted_size_ || files_ != actual.files_ ||
                    directories_ != actual.directories_ || digest_ != actual.digest_ ||
                    links_.has_value() != actual.links_.has_value())
                    return false;
                if (utils::compression::skipsExisting(expected_policy_) !=
                        actual.skipped_.has_value() ||
                    (actual.skipped_ &&
                     (actual.links_ || actual.skipped_->policy_ != expected_policy_ ||
                      !actual.skipped_->valid(files_, extracted_size_))))
                    return false;
                if (!links_)
                    return true;
                const auto& result = *actual.links_;
                return result.valid() && result.symbolic_ == links_->symbolic_ &&
                       result.hard_ == links_->hard_ &&
                       (allow_copy_ || (!result.copied_symbolic_ && !result.copied_hard_)) &&
                       extracted_size_ <= (1ULL << 40) - result.copied_bytes_ &&
                       result.copied_bytes_ <=
                           extracted_size_ * (result.copied_symbolic_ + result.copied_hard_);
            }
            auto operator==(const ArchiveReceipt&) const -> bool = default;
    };
} // namespace netdisk::repository
