#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferEstimate.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace netdisk::service::transfer
{
    struct FileProbe
    {
            std::string directory_, name_, id_, action_;
            std::uint64_t size_{};
            bool confirmed_{};
            std::uint32_t first_{};
    };
    struct FileProbeReply
    {
            std::string id_, signatures_, issue_;
            std::uint64_t basis_{};
            bool exists_{};
            std::optional<std::uint64_t> available_;
    };

    struct FileCandidate
    {
            std::filesystem::path path_;
            std::uint64_t size_{};
            std::string version_;
            bool exists_{};
            void inspect(bool source);
            void verify() const;
            auto signatures(std::stop_token stop) const -> std::string;
            auto match(std::uint64_t basis, std::string_view signatures, DeltaEstimate&,
                       std::stop_token stop) const -> utils::delta::DeltaPlan;
    };
    auto eligibleFile(std::uint64_t) -> bool;
    void estimateFile(DeltaEstimate&, bool upload, bool grpc, const FileProbeReply&,
                      std::uint64_t size, const utils::delta::DeltaPlan&, std::string reason,
                      std::uint64_t instructionBytes);
} // namespace netdisk::service::transfer
