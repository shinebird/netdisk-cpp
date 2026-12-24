#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferAdmission.hpp"

#include <string>

namespace netdisk::service::runtime
{
    struct ServerStatus
    {
            std::string instance_;
            std::uint64_t sequence_{}, uptime_ms_{};
            core::work::WorkStatistics work_;
            transfer::AdmissionStatistics transfer_;
    };

    // Resolve protocol strings to static storage for the non-owning work statistics.
    auto reason(std::string_view value) -> std::string_view;
    void validate(const ServerStatus& status);
} // namespace netdisk::service::runtime
