#pragma once

#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace netdisk::utils::delta
{
    struct DeltaSlice
    {
            bool copy_{};
            std::uint64_t source_offset_{}, output_offset_{}, length_{};
    };

    // Slice an already validated plan. A checkpoint may split even a single COPY block.
    class DeltaCursor
    {
            const DeltaPlan& plan_;
            std::size_t index_{};
            std::uint64_t start_{}, offset_{};

        public:
            explicit DeltaCursor(const DeltaPlan& plan) : plan_(plan) {}
            void seek(std::uint64_t confirmed)
            {
                if (confirmed > plan_.size_)
                    throw std::invalid_argument("Invalid delta position");
                if (confirmed < start_)
                {
                    index_ = 0;
                    start_ = 0;
                }
                while (index_ < plan_.ops_.size() &&
                       confirmed - start_ >= plan_.ops_[index_].length_)
                    start_ += plan_.ops_[index_++].length_;
                offset_ = confirmed;
            }
            auto next(std::uint64_t limit) -> std::optional<DeltaSlice>
            {
                if (!limit || offset_ == plan_.size_)
                    return {};
                const auto& op = plan_.ops_.at(index_);
                auto skip = offset_ - start_;
                auto n = std::min(limit, op.length_ - skip);
                DeltaSlice slice{op.copy_, op.offset_ + skip, offset_, n};
                seek(offset_ + n);
                return slice;
            }
    };
} // namespace netdisk::utils::delta
