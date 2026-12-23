#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace netdisk::service::transfer
{
    auto parseRate(std::string_view value) -> std::uint64_t
    {
        std::uint64_t n{};
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), n);
        if (error != std::errc{})
            throw std::invalid_argument("Invalid transfer rate");
        const std::string_view unit(end, value.data() + value.size());
        std::uint64_t multiplier = 1;
        if (unit == "K" || unit == "KiB/s")
            multiplier = 1024;
        else if (unit == "M" || unit == "MiB/s")
            multiplier = 1048576;
        else if (unit == "G" || unit == "GiB/s")
            multiplier = 1073741824;
        else if (unit == "Mbps")
            multiplier = 125000;
        else if (unit == "Gbps")
            multiplier = 125000000;
        else if (!unit.empty() && unit != "B/s")
            throw std::invalid_argument("Invalid transfer rate unit");
        if (n > max_rate / multiplier)
            throw std::invalid_argument("Transfer rate out of range");
        return n * multiplier;
    }

    void TokenBucket::refill(std::uint64_t rate, Clock::time_point now)
    {
        constexpr std::uint64_t billion = 1000000000;
        if (rate_ && now > time_)
        {
            const auto ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - time_).count();
            if (ns >= billion)
                tokens_ = capacity_;
            else
            {
                const auto fraction = (rate_ % billion) * ns + remainder_;
                tokens_ = std::min(capacity_, tokens_ + rate_ / billion * ns + fraction / billion);
                remainder_ = fraction % billion;
            }
            if (tokens_ == capacity_)
                remainder_ = 0;
        }
        if (rate != rate_)
        {
            capacity_ = std::clamp<std::uint64_t>(rate / 10, 1, 1048576);
            tokens_ = rate_ ? std::min(tokens_, capacity_) : capacity_;
            remainder_ = 0;
            rate_ = rate;
        }
        time_ = now;
    }
    auto TokenBucket::available() const -> std::uint64_t { return rate_ ? tokens_ : UINT64_MAX; }
    void TokenBucket::charge(std::uint64_t n)
    {
        if (rate_)
            tokens_ -= n;
    }
    void TokenBucket::refund(std::uint64_t n)
    {
        if (rate_)
            tokens_ = std::min(capacity_, tokens_ + n);
    }
} // namespace netdisk::service::transfer
