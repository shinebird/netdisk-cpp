#pragma once

#include "netdisk-cpp/repository/generic/TaskIndex.hpp"

namespace netdisk::repository::memory
{
    class TransferTaskRepository : public TaskIndex
    {
        public:
            auto capabilities() const noexcept -> StoreCapabilities { return {false, true}; }
            auto insert(TransferTaskRecord& row) -> bool;
            void save(TransferTaskRecord& row);
            void recover(std::int64_t now) { purge(now); }
            auto setRate(std::int64_t owner, TaskRateChange change, std::int64_t now)
                -> TaskNameResult;
            auto renameTask(std::int64_t owner, TaskNameChange change, std::int64_t now)
                -> TaskNameResult;
            auto setVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                               bool hidden, std::int64_t now) -> TaskVisibilityResults;
            void purge(std::int64_t now);

        private:
            std::int64_t sequence_{};
    };
} // namespace netdisk::repository::memory
