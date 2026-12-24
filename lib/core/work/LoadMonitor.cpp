#include "netdisk-cpp/core/work/LoadMonitor.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <utility>

#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#elif defined(__linux__)
    #include <fstream>
    #include <string>
#endif

namespace netdisk::core::work
{
    using namespace std::chrono_literals;
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();

    auto LoadMonitor::parseCpuLine(std::string_view line) -> std::optional<CpuTimes>
    {
        if (!line.starts_with("cpu "))
            return std::nullopt;
        line.remove_prefix(4);
        // user through steal. Linux already includes guest time in user and nice.
        std::array<std::uint64_t, 8> values{};
        std::uint64_t total{};
        for (auto& value : values)
        {
            const auto first = line.find_first_not_of(" \t");
            if (first == line.npos)
                return std::nullopt;
            const auto end = line.data() + line.size();
            const auto result = std::from_chars(line.data() + first, end, value);
            if (result.ec != std::errc{} ||
                (result.ptr != end && *result.ptr != ' ' && *result.ptr != '\t') ||
                value > maximum - total)
                return std::nullopt;
            total += value;
            line = std::string_view(result.ptr, end);
        }
        return CpuTimes{values[3] + values[4], total};
    }

    auto LoadMonitor::systemTimes() -> std::optional<CpuTimes>
    {
#ifdef _WIN32
        FILETIME idle, kernel, user;
        if (!GetSystemTimes(&idle, &kernel, &user))
            return std::nullopt;
        auto count = [](FILETIME t)
        { return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        if (count(user) > maximum - count(kernel))
            return std::nullopt;
        return CpuTimes{count(idle), count(kernel) + count(user)};
#elif defined(__linux__)
        std::ifstream input("/proc/stat");
        std::string line;
        if (std::getline(input, line))
            return parseCpuLine(line);
        return std::nullopt;
#else
        return std::nullopt;
#endif
    }

    auto LoadMonitor::sample(Clock::time_point now, std::optional<CpuTimes> times,
                             std::chrono::milliseconds max_gap) -> std::optional<unsigned>
    {
        const auto last = std::exchange(last_, now);
        const auto old = std::exchange(previous_, times);
        if (!old || !times || now <= last || now - last >= max_gap ||
            times->total_ <= old->total_ || times->idle_ < old->idle_)
            return std::nullopt;
        const auto total = times->total_ - old->total_;
        const auto idle = times->idle_ - old->idle_;
        if (idle > total || total - idle > maximum / 10000)
            return std::nullopt;
        return static_cast<unsigned>((total - idle) * 10000 / total);
    }

    auto AutoController::cooldown(Clock::time_point now) const -> unsigned
    {
        return now >= until_ ? 0U
                             : static_cast<unsigned>(
                                   std::chrono::ceil<std::chrono::seconds>(until_ - now).count());
    }

    auto AutoController::update(Clock::time_point now, std::optional<unsigned> load,
                                unsigned outstanding) -> unsigned
    {
        high_ = load && *load >= 8500 && *load <= 10000 ? std::min(5U, high_ + 1) : 0;
        low_ = load && *load <= 5500 ? std::min(15U, low_ + 1) : 0;
        if (now >= until_ &&
            ((target_ == 2 && high_ == 5) || (target_ == 1 && low_ == 15 && outstanding)))
        {
            target_ = target_ == 2 ? 1 : 2;
            until_ = now + 30s;
        }
        return target_;
    }
} // namespace netdisk::core::work
