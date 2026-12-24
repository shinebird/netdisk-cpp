#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"

#include <memory>

namespace netdisk::service::transfer
{
    struct AdmissionStatistics
    {
            TransferLimits limits_;
            unsigned sending_{}, receiving_{};
            std::uint64_t rejected_send_{}, rejected_receive_{}, rejected_user_{};
    };
    class TransferAdmission
    {
            struct State;
            std::shared_ptr<State> state_;

        public:
            explicit TransferAdmission(TransferLimits limits);
            auto statistics() const -> AdmissionStatistics;
            void update(TransferLimits limits);
            auto acquire(std::int64_t owner, Direction direction) -> std::shared_ptr<void>;
    };
} // namespace netdisk::service::transfer
