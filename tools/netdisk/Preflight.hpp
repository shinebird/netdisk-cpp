#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <chrono>
#include <iostream>
namespace netdisk::tools
{
    struct PreflightDisplay
    {
            using Clock = std::chrono::steady_clock;
            Clock::time_point start_ = Clock::now(), last_{};
            void operator()(const service::transfer::PreflightProgress& p)
            {
                const auto now = Clock::now();
                if (!p.terminal() && !p.remote_unconfirmed_ &&
                    now - last_ < std::chrono::milliseconds(500))
                    return;
                last_ = now;
                auto info = service::http::encodeProgress(p);
                info["type"] = "preflight";
                info["elapsedMs"] =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - start_).count();
                const auto seconds = std::chrono::duration<double>(now - start_).count();
                if (seconds > 0.5)
                    info["entriesPerSecond"] = std::max(p.enumerated_, p.scanned_) / seconds;
                std::cerr << boost::json::serialize(info) << '\n';
            }
    };
    inline auto outputPreflight(const service::transfer::PreflightReport& report) -> int
    {
        std::cout << boost::json::serialize(service::http::encodeReport(report)) << '\n';
        return report.errors_ ? 1 : report.incomplete_ ? 2 : 0;
    }
} // namespace netdisk::tools
