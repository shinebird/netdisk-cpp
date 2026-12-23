#include "netdisk-cpp/repository/generic/TaskIndex.hpp"

#include <algorithm>
#include <limits>
#include <tuple>

#include <boost/uuid/random_generator.hpp>

namespace netdisk::repository
{
    namespace
    {
        auto expired(const TransferTaskRecord& row, std::int64_t now) -> bool
        {
            return row.expires_ && row.expires_ <= now;
        }
    } // namespace

    auto newTaskInstance() -> std::string
    {
        const auto id = boost::uuids::random_generator()();
        constexpr std::string_view digits{"0123456789abcdef"};
        std::string result;
        result.reserve(32);
        for (const auto byte : id)
        {
            result += digits[byte >> 4];
            result += digits[byte & 15];
        }
        return result;
    }

    auto TaskIndex::planName(const Key& key, const TaskNameChange& change, std::int64_t now) const
        -> TaskNameResult
    {
        using enum TaskNameResult;
        const auto it = rows_.find(key);
        if (it == rows_.end() || expired(it->second, now))
            return missing;
        if (it->second.sequence_ != change.sequence_)
            return stale;
        const auto& info = it->second.info_;
        if (info.name_version_ != change.expected_version_)
            return conflict;
        if (info.display_name_ == change.name_)
            return unchanged;
        return info.name_version_ == std::numeric_limits<std::uint32_t>::max() ? conflict : changed;
    }

    auto TaskIndex::planRate(const Key& key, const TaskRateChange& change, std::int64_t now) const
        -> TaskNameResult
    {
        using enum TaskNameResult;
        const auto it = rows_.find(key);
        if (it == rows_.end() || expired(it->second, now))
            return missing;
        if (it->second.sequence_ != change.sequence_)
            return stale;
        const auto& info = it->second.info_;
        if ((info.state_ != TaskState::queued && info.state_ != TaskState::running) ||
            info.limit_version_ != change.expected_version_ || change.rate_ > 9007199254740991ULL)
            return conflict;
        if (info.limit_ == change.rate_)
            return unchanged;
        return info.limit_version_ == UINT32_MAX ? conflict : changed;
    }
    void TaskIndex::publishRate(const Key& key, const TaskRateChange& change)
    {
        auto& info = rows_.at(key).info_;
        info.limit_ = change.rate_;
        ++info.limit_version_;
    }

    void TaskIndex::publishName(const Key& key, TaskNameChange& change)
    {
        auto& info = rows_.at(key).info_;
        info.display_name_ = std::move(change.name_);
        ++info.name_version_;
    }

    // Execution and verification hold their own snapshots across asynchronous work.
    // A newer name or visibility change belongs to the committed index.
    void TaskIndex::publishExecution(TransferTaskRecord& stored, const TransferTaskRecord& row)
    {
        auto next = row;
        next.info_.display_name_ = std::move(stored.info_.display_name_);
        next.info_.name_version_ = stored.info_.name_version_;
        next.info_.limit_ = stored.info_.limit_;
        next.info_.limit_version_ = stored.info_.limit_version_;
        next.info_.hidden_ = stored.info_.hidden_;
        stored = std::move(next);
    }

    auto TaskIndex::planVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                                   bool hidden, std::int64_t now) const -> TaskVisibilityResults
    {
        using enum TaskVisibilityResult;
        TaskVisibilityResults results;
        results.reserve(changes.size());
        for (const auto& change : changes)
        {
            auto it = rows_.find({owner, change.id_});
            if (it == rows_.end() || expired(it->second, now))
            {
                results.push_back(missing);
                continue;
            }
            const auto& row = it->second;
            if (row.sequence_ != change.sequence_)
                results.push_back(stale);
            else if (row.revision_ != change.revision_)
                results.push_back(busy);
            else if (row.phase_ != TaskPhase::finished || row.info_.state_ == TaskState::uncertain)
                results.push_back(invalid);
            else
                results.push_back(row.info_.hidden_ == hidden ? unchanged : changed);
        }
        return results;
    }

    void TaskIndex::publishVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                                      const TaskVisibilityResults& results, bool hidden)
    {
        // No allocating key lookups after commit. A sequence is unique across all tasks.
        for (auto& [key, row] : rows_)
        {
            if (key.first != owner)
                continue;
            for (std::size_t i = 0; i < changes.size(); ++i)
                if (results[i] == TaskVisibilityResult::changed &&
                    row.sequence_ == changes[i].sequence_)
                {
                    row.info_.hidden_ = hidden;
                    break;
                }
        }
    }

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
