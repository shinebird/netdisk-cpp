#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"

namespace netdisk::service::transfer
{
    TransferResourceManager::TransferResourceManager(boost::asio::any_io_executor ex,
                                                     TransferLimits limits, std::stop_token stop)
        : admission_(limits), send_(ex, limits.send_, limits.user_send_, stop),
          receive_(ex, limits.receive_, limits.user_receive_, stop)
    {
    }
    void TransferResourceManager::update(TransferLimits limits)
    {
        admission_.update(limits);
        send_.update(limits.send_, limits.user_send_);
        receive_.update(limits.receive_, limits.user_receive_);
    }
    // Unary delta plans have no open body, but share the same byte budgets.
    auto TransferResourceManager::charge(std::int64_t owner, Direction direction, std::size_t bytes,
                                         std::stop_token stop) -> boost::cobalt::task<void>
    {
        auto flow = (direction == Direction::send ? send_ : receive_).make({}, owner, {});
        if (flow.limited())
            co_await flow.consume(bytes, stop);
    }
    auto TransferResourceManager::open(std::int64_t owner, Direction direction,
                                       std::shared_ptr<RatePolicy> policy)
        -> std::optional<TransferFlow>
    {
        auto lease = admission_.acquire(owner, direction);
        if (!lease)
            return {};
        return (direction == Direction::send ? send_ : receive_)
            .make(std::move(lease), owner, std::move(policy));
    }
} // namespace netdisk::service::transfer
