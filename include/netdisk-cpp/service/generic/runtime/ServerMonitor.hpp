#pragma once

#include "netdisk-cpp/core/work/LoadMonitor.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerStatus.hpp"

#include <mutex>

namespace netdisk::service::runtime
{
    class ServerMonitor
    {
            using Clock = std::chrono::steady_clock;
            core::work::WorkManager& workers_;
            const Clock::time_point started_ = Clock::now();
            const std::string instance_;
            std::mutex mutex_;
            std::uint64_t sequence_{}, mode_changes_{};
            core::work::LoadMonitor manual_;
            std::optional<unsigned> cpu_;
            Clock::time_point sampled_{}, next_{};
            ServerStatus broadcast_;

        public:
            explicit ServerMonitor(core::work::WorkManager& workers);
            auto snapshot(bool subscription = false) -> ServerStatus;
    };
} // namespace netdisk::service::runtime
