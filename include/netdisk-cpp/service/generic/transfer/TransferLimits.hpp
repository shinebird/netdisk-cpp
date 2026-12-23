#pragma once

#include <chrono>
#include <cstdint>
#include <string_view>

namespace netdisk::service::transfer
{
    enum class Direction
    {
        send,
        receive
    };

    struct TransferLimits
    {
            std::uint64_t send_{}, receive_{}, user_send_{}, user_receive_{};
            unsigned sending_{}, receiving_{}, per_user_{};
    };

    auto parseRate(std::string_view value) -> std::uint64_t;
    inline constexpr std::uint64_t max_rate = 9007199254740991ULL;

    // One clock domain for all levels of the same admission decision.
    class TokenBucket
    {
        public:
            using Clock = std::chrono::steady_clock;
            void refill(std::uint64_t rate, Clock::time_point now);
            auto available() const -> std::uint64_t;
            void charge(std::uint64_t n);
            void refund(std::uint64_t n);

        private:
            Clock::time_point time_{};
            std::uint64_t rate_{}, tokens_{}, capacity_{}, remainder_{};
    };
} // namespace netdisk::service::transfer
