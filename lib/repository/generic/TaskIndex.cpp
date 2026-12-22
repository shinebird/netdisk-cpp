#include "netdisk-cpp/repository/generic/TaskIndex.hpp"

#include <algorithm>
#include <tuple>

namespace netdisk::repository
{
    namespace
    {
        auto expired(const TransferTaskRecord& row, std::int64_t now) -> bool
        {
            return row.expires_ && row.expires_ <= now;
        }
    } // namespace

    auto TaskIndex::find(std::int64_t owner, const std::string& id, std::int64_t now)
        -> std::optional<TransferTaskRecord>
    {
        std::lock_guard lock(mutex_);
        auto it = rows_.find({owner, id});
        if (it == rows_.end() || expired(it->second, now))
            return {};
        return it->second;
    }
    auto TaskIndex::list(std::int64_t owner, std::int64_t now) -> TaskRecords
    {
        std::lock_guard lock(mutex_);
        TaskRecords result;
        for (auto it = rows_.lower_bound({owner, {}});
             it != rows_.end() && it->first.first == owner; ++it)
            if (!expired(it->second, now))
                result.push_back(it->second);
        std::ranges::sort(result, std::greater{}, &TransferTaskRecord::sequence_);
        return result;
    }
    void TaskIndex::expire(std::int64_t now)
    {
        std::erase_if(rows_, [&](const auto& item) { return expired(item.second, now); });
    }
    void TaskIndex::trim(std::int64_t owner)
    {
        auto first = rows_.end(), personal = rows_.end();
        int count{}, total{};
        auto order = [](const auto& it)
        { return std::tie(it->second.info_.finished_, it->second.sequence_); };
        for (auto it = rows_.begin(); it != rows_.end(); ++it)
        {
            if (!it->second.expires_)
                continue;
            ++total;
            if (first == rows_.end() || order(it) < order(first))
                first = it;
            if (it->first.first == owner)
            {
                ++count;
                if (personal == rows_.end() || order(it) < order(personal))
                    personal = it;
            }
        }
        if (count > task_owner_limit)
            rows_.erase(personal);
        else if (total > task_total_limit)
            rows_.erase(first);
    }

    void TaskIndex::recoverInterrupted(TransferTaskRecord& row, std::int64_t now)
    {
        auto& info = row.info_;
        const bool ready = row.phase_ == TaskPhase::commit_ready;
        const bool legacy = row.phase_ == TaskPhase::executing &&
                            info.kind_ == TaskKind::batch_upload &&
                            info.peer_protocol_ == PeerProtocol::https && !info.verified_https_;
        info.state_ = ready || legacy ? TaskState::uncertain : TaskState::stopped;
        info.error_ = ready || legacy ? "RECEIPT_UNKNOWN" : "SERVER_RESTARTED";
        info.progress_incomplete_ = row.phase_ == TaskPhase::executing;
        info.finished_ = now;
        row.phase_ = TaskPhase::finished;
        row.expires_ = now + task_retention_seconds * 1000LL;
    }
} // namespace netdisk::repository
