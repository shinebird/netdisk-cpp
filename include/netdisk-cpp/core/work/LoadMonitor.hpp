#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace netdisk::core::work
{
    struct CpuTimes
    {
            std::uint64_t idle_, total_;
    };

    class LoadMonitor
    {
        public:
            using Clock = std::chrono::steady_clock;
            static auto parseCpuLine(std::string_view line) -> std::optional<CpuTimes>;
            static auto systemTimes() -> std::optional<CpuTimes>;
            auto sample(Clock::time_point now, std::optional<CpuTimes> times,
                        std::chrono::milliseconds max_gap = std::chrono::milliseconds(1500))
                -> std::optional<unsigned>;

        private:
            std::optional<CpuTimes> previous_;
            Clock::time_point last_{};
    };

    class AutoController
    {
        public:
            using Clock = std::chrono::steady_clock;
            auto update(Clock::time_point now, std::optional<unsigned> load, unsigned outstanding)
                -> unsigned;
            [[nodiscard]] auto cooldown(Clock::time_point now) const -> unsigned;

        private:
            unsigned high_{}, low_{}, target_ = 2;
            Clock::time_point until_{};
    };
} // namespace netdisk::core::work
