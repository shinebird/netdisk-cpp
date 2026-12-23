#include "netdisk-cpp/service/generic/transfer/TransferAdmission.hpp"

#include <map>
#include <mutex>

namespace netdisk::service::transfer
{
    struct TransferAdmission::State
    {
            std::mutex mutex_;
            TransferLimits limits_;
            unsigned sending_{}, receiving_{};
            std::map<std::int64_t, unsigned> counts_;
    };
    TransferAdmission::TransferAdmission(TransferLimits limits) : state_(std::make_shared<State>())
    {
        update(limits);
    }
    void TransferAdmission::update(TransferLimits limits)
    {
        std::scoped_lock lock(state_->mutex_);
        state_->limits_ = limits;
    }
    auto TransferAdmission::acquire(std::int64_t owner, Direction direction)
        -> std::shared_ptr<void>
    {
        auto& state = *state_;
        bool send = direction == Direction::send;
        {
            std::scoped_lock lock(state.mutex_);
            const auto limit = send ? state.limits_.sending_ : state.limits_.receiving_;
            auto& active = send ? state.sending_ : state.receiving_;
            if (limit && active >= limit)
                return {};
            auto& count = state.counts_[owner];
            if (state.limits_.per_user_ && count >= state.limits_.per_user_)
                return {};
            ++active;
            ++count;
        }
        return std::shared_ptr<void>(&state, [s = state_, owner, send](void*)
                                     {
                                         std::scoped_lock lock(s->mutex_);
                                         --(send ? s->sending_ : s->receiving_);
                                         if (!--s->counts_.at(owner))
                                             s->counts_.erase(owner);
                                     });
    }
} // namespace netdisk::service::transfer
