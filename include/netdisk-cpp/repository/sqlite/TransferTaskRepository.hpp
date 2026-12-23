#pragma once

#include "netdisk-cpp/repository/generic/TaskIndex.hpp"
#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

#include <memory>

namespace netdisk::repository::sqlite
{
    class TransferTaskRepository : public TaskIndex
    {
        public:
            explicit TransferTaskRepository(std::shared_ptr<UploadDatabase> database);
            auto capabilities() const noexcept -> StoreCapabilities { return {true, false}; }
            auto insert(TransferTaskRecord& row) -> bool;
            void save(TransferTaskRecord& row);
            void recover(std::int64_t now);
            auto setRate(std::int64_t owner, TaskRateChange change, std::int64_t now)
                -> TaskNameResult;
            auto renameTask(std::int64_t owner, TaskNameChange change, std::int64_t now)
                -> TaskNameResult;
            auto setVisibility(std::int64_t owner, const TaskVisibilityChanges& changes,
                               bool hidden, std::int64_t now) -> TaskVisibilityResults;
            void purge(std::int64_t now);

        private:
            std::shared_ptr<UploadDatabase> database_;
    };
} // namespace netdisk::repository::sqlite
