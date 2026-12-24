#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferAdmission.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimiter.hpp"

#include <optional>

namespace netdisk::service::transfer
{
    class TransferResourceManager
    {
            TransferAdmission admission_;
            TransferLimiter send_, receive_;

        public:
            TransferResourceManager(boost::asio::any_io_executor ex, TransferLimits limits,
                                    std::stop_token stop = {});
            auto statistics() const -> AdmissionStatistics { return admission_.statistics(); }
            void update(TransferLimits limits);
            auto charge(std::int64_t owner, Direction direction, std::size_t bytes,
                        std::stop_token stop) -> boost::cobalt::task<void>;
            auto open(std::int64_t owner, Direction direction,
                      std::shared_ptr<RatePolicy> policy = {}) -> std::optional<TransferFlow>;
    };
    inline auto admit(const std::shared_ptr<TransferResourceManager>& resources, std::int64_t owner,
                      Direction direction, std::shared_ptr<RatePolicy> policy = {})
        -> std::optional<TransferFlow>
    {
        if (resources)
            return resources->open(owner, direction, std::move(policy));
        return TransferFlow{};
    }
} // namespace netdisk::service::transfer
