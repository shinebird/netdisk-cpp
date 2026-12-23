#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"

#include <memory>

namespace netdisk::service::transfer
{
    class TransferAdmission
    {
            struct State;
            std::shared_ptr<State> state_;

        public:
            explicit TransferAdmission(TransferLimits limits);
            void update(TransferLimits limits);
            auto acquire(std::int64_t owner, Direction direction) -> std::shared_ptr<void>;
    };
} // namespace netdisk::service::transfer
