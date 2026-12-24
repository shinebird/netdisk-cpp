#include "netdisk-cpp/service/generic/transfer/TransferAdmission.hpp"

#include <map>
#include <mutex>

namespace netdisk::service::transfer
{
    struct TransferAdmission::State
    {
            std::mutex mutex_;
            AdmissionStatistics stats_;
            std::map<std::int64_t, unsigned> counts_;
    };
    TransferAdmission::TransferAdmission(TransferLimits limits) : state_(std::make_shared<State>())
    {
        update(limits);
    }
    void TransferAdmission::update(TransferLimits limits)
    {
        std::scoped_lock lock(state_->mutex_);
        state_->stats_.limits_ = limits;
    }
    auto TransferAdmission::statistics() const -> AdmissionStatistics
    {
        std::scoped_lock lock(state_->mutex_);
        return state_->stats_;
    }
    auto TransferAdmission::acquire(std::int64_t owner, Direction direction)
        -> std::shared_ptr<void>
    {
        auto& state = *state_;
        bool send = direction == Direction::send;
        {
            std::scoped_lock lock(state.mutex_);
            auto& stats = state.stats_;
            const auto limit = send ? stats.limits_.sending_ : stats.limits_.receiving_;
            auto& active = send ? stats.sending_ : stats.receiving_;
            if (limit && active >= limit)
            {
                ++(send ? stats.rejected_send_ : stats.rejected_receive_);
                return {};
            }
            auto& count = state.counts_[owner];
            if (stats.limits_.per_user_ && count >= stats.limits_.per_user_)
            {
                ++stats.rejected_user_;
                return {};
            }
            ++active;
            ++count;
        }
        return std::shared_ptr<void>(&state, [s = state_, owner, send](void*)
                                     {
                                         std::scoped_lock lock(s->mutex_);
                                         --(send ? s->stats_.sending_ : s->stats_.receiving_);
                                         if (!--s->counts_.at(owner))
                                             s->counts_.erase(owner);
                                     });
    }
} // namespace netdisk::service::transfer
