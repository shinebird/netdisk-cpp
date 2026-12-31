#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <stop_token>

#include <boost/asio/any_io_executor.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    namespace pacing
    {
        struct State;
        struct Stream;
    } // namespace pacing
    struct RatePolicy
    {
            std::atomic_uint64_t rate_{}, wait_ms_{}, ceiling_{};
            // Different limiter strands may queue requests for the same task.
            std::atomic_uint64_t pending_{};
            explicit RatePolicy(std::uint64_t rate = 0) : rate_(rate) {}
            [[nodiscard]] auto waiting() const noexcept -> bool
            {
                return pending_.load(std::memory_order_relaxed) != 0;
            }
    };
    class RateGrant
    {
            std::shared_ptr<pacing::Stream> stream_;
            std::size_t size_{};

        public:
            RateGrant(std::shared_ptr<pacing::Stream> stream, std::size_t size);
            RateGrant(RateGrant&&) noexcept = default;
            ~RateGrant();
            auto size() const -> std::size_t { return size_; }
            void commit(std::size_t n);
    };
    class TransferFlow
    {
            std::shared_ptr<void> lease_;
            std::shared_ptr<pacing::Stream> stream_;
            friend class TransferLimiter;

        public:
            auto effectiveLimit() const -> std::uint64_t;
            auto limited() const -> bool;
            auto acquire(std::size_t requested, std::stop_token stop = {}) const
                -> boost::cobalt::task<RateGrant>;
            auto consume(std::size_t bytes, std::stop_token stop = {}) const
                -> boost::cobalt::task<void>;
    };
    class TransferLimiter
    {
            std::shared_ptr<pacing::State> state_;

        public:
            TransferLimiter(boost::asio::any_io_executor ex, std::uint64_t global,
                            std::uint64_t user, std::stop_token stop);
            void update(std::uint64_t global, std::uint64_t user);
            auto make(std::shared_ptr<void> lease, std::int64_t owner,
                      std::shared_ptr<RatePolicy> policy) const -> TransferFlow;
    };
} // namespace netdisk::service::transfer
