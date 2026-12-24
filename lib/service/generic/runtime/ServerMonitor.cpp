#include "netdisk-cpp/service/generic/runtime/ServerMonitor.hpp"
#include "netdisk-cpp/repository/generic/TransferTaskRecord.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp" // IWYU pragma: keep

#include <stdexcept>

namespace netdisk::service::runtime
{
    using namespace std::chrono_literals;

    auto reason(std::string_view value) -> std::string_view
    {
        for (auto name :
             {"startup", "manual", "high-load", "low-load", "sample", "sample-unavailable"})
            if (value == name)
                return name;
        throw std::invalid_argument("Unknown work mode reason");
    }
    void validate(const ServerStatus& status)
    {
        if (!status.sequence_ || status.instance_.size() != 32 ||
            status.instance_.find_first_not_of("0123456789abcdef") != std::string::npos ||
            status.work_.cpu_busy_.value_or(0) > 10000)
            throw std::invalid_argument("Invalid server status");
    }

    ServerMonitor::ServerMonitor(core::work::WorkManager& workers)
        : workers_(workers), instance_(repository::newTaskInstance())
    {
    }

    auto ServerMonitor::snapshot(bool subscription) -> ServerStatus
    {
        // A subscriber pulls the latest shared frame. No subscriber means no sampling timer.
        {
            std::lock_guard lock(mutex_);
            if (subscription && Clock::now() < next_)
                return broadcast_;
        }
        ServerStatus s;
        s.instance_ = instance_;
        s.work_ = workers_.statistics();
        if (workers_.transfers_)
            s.transfer_ = workers_.transfers_->statistics();
        auto& w = s.work_;
        const auto manual = w.mode_ != core::work::WorkMode::automatic;
        auto times =
            manual ? core::work::LoadMonitor::systemTimes() : std::optional<core::work::CpuTimes>{};
        std::lock_guard lock(mutex_);
        const auto now = Clock::now();
        if (subscription && now < next_)
            return broadcast_;
        if (mode_changes_ != w.mode_changes_)
        {
            manual_ = {};
            sampled_ = {};
            cpu_.reset();
            mode_changes_ = w.mode_changes_;
        }
        if (manual)
        {
            // Display samples are independent of AutoController. Gaps invalidate the baseline.
            if (sampled_ == Clock::time_point{} || now - sampled_ >= 1s)
            {
                cpu_ = manual_.sample(now, times, 5s);
                sampled_ = now;
            }
            w.cpu_busy_ = cpu_;
        }
        s.uptime_ms_ =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count();
        s.sequence_ = ++sequence_;
        if (subscription)
        {
            broadcast_ = s;
            next_ = now + 2s;
        }
        return s;
    }
} // namespace netdisk::service::runtime
