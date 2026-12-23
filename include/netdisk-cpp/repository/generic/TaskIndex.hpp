#pragma once

#include "netdisk-cpp/repository/generic/TransferTaskRepository.hpp"

#include <map>
#include <mutex>

namespace netdisk::repository
{
    // SQLite publishes to this index only after commit. Readers never take the DB lock.
    class TaskIndex
    {
        public:
            auto find(std::int64_t owner, const std::string& id, std::int64_t now)
                -> std::optional<TransferTaskRecord>;
            auto list(std::int64_t owner, std::int64_t now) -> TaskRecords;

        protected:
            using Key = std::pair<std::int64_t, std::string>;
            std::mutex mutex_;
            std::map<Key, TransferTaskRecord> rows_;
            // Called under mutex_. SQLite releases the index lock during its transaction.
            auto planRate(const Key& key, const TaskRateChange& change, std::int64_t now) const
                -> TaskNameResult;
            void publishRate(const Key& key, const TaskRateChange& change);
            auto planName(const Key& key, const TaskNameChange& change, std::int64_t now) const
                -> TaskNameResult;
            void publishName(const Key& key, TaskNameChange& change);
            static void publishExecution(TransferTaskRecord& stored, const TransferTaskRecord& row);
            auto planVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                                bool hidden, std::int64_t now) const -> TaskVisibilityResults;
            void publishVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                                   const TaskVisibilityResults& results, bool hidden);
            void trim(std::int64_t owner);
            void expire(std::int64_t now);
            static void recoverInterrupted(TransferTaskRecord& row, std::int64_t now);
    };
} // namespace netdisk::repository
