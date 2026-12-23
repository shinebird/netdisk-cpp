#pragma once

#include "netdisk-cpp/repository/generic/StoreCapabilities.hpp"
#include "netdisk-cpp/repository/generic/TransferTaskRecord.hpp"

#include <vector>

#include <proxy/proxy.h>

namespace netdisk::repository
{
    inline constexpr int task_owner_limit = 100;
    inline constexpr int task_total_limit = 1000;
    inline constexpr int task_retention_seconds = 24 * 60 * 60;
    using TaskRecords = std::vector<TransferTaskRecord>;

    struct TaskNameChange
    {
            std::string id_;
            std::int64_t sequence_{};
            std::uint32_t expected_version_{};
            std::string name_;
    };
    enum class TaskNameResult : std::uint8_t
    {
        changed,
        unchanged,
        missing,
        stale,
        conflict
    };
    PRO_DEF_MEM_DISPATCH(RenameTransferTask, renameTask);
    struct TaskRateChange
    {
            std::string id_;
            std::int64_t sequence_{};
            std::uint32_t expected_version_{};
            std::uint64_t rate_{};
    };
    PRO_DEF_MEM_DISPATCH(SetTaskRate, setRate);

    struct TaskVisibilityChange
    {
            std::string id_;
            std::int64_t sequence_, revision_;
    };
    enum class TaskVisibilityResult : std::uint8_t
    {
        changed,
        unchanged,
        missing,
        stale,
        busy,
        invalid
    };
    using TaskVisibilityChanges = std::vector<TaskVisibilityChange>;
    using TaskVisibilityResults = std::vector<TaskVisibilityResult>;
    PRO_DEF_MEM_DISPATCH(SetTransferTaskVisibility, setVisibility);
    PRO_DEF_MEM_DISPATCH(TaskStoreCapabilities, capabilities);
    PRO_DEF_MEM_DISPATCH(InsertTransferTask, insert);
    PRO_DEF_MEM_DISPATCH(SaveTransferTask, save);
    PRO_DEF_MEM_DISPATCH(FindTransferTask, find);
    PRO_DEF_MEM_DISPATCH(ListTransferTasks, list);
    PRO_DEF_MEM_DISPATCH(RecoverTransferTasks, recover);
    PRO_DEF_MEM_DISPATCH(PurgeTransferTasks, purge);

    // find/list read the bounded index only. Other calls may perform blocking I/O.
    // A successful insert assigns a sequence, each successful save advances revision.
    struct TransferTaskRepository
        : pro::facade_builder::add_convention<
              TaskStoreCapabilities,
              StoreCapabilities()
                  const noexcept>::add_convention<SetTaskRate,
                                                  TaskNameResult(std::int64_t, TaskRateChange,
                                                                 std::int64_t)>::
              add_convention<RenameTransferTask,
                             TaskNameResult(std::int64_t, TaskNameChange, std::int64_t)>::
                  add_convention<SetTransferTaskVisibility,
                                 TaskVisibilityResults(
                                     std::int64_t, const TaskVisibilityChanges&, bool,
                                     std::int64_t)>::add_convention<InsertTransferTask,
                                                                    bool(TransferTaskRecord&)>::
                      add_convention<SaveTransferTask, void(TransferTaskRecord&)>::add_convention<
                          FindTransferTask, std::optional<TransferTaskRecord>(
                                                std::int64_t, const std::string&, std::int64_t)>::
                          add_convention<ListTransferTasks,
                                         TaskRecords(std::int64_t, std::int64_t)>::
                              add_convention<RecoverTransferTasks, void(std::int64_t)>::
                                  add_convention<PurgeTransferTasks, void(std::int64_t)>::build
    {
    };
    using TransferTaskStore = pro::proxy<TransferTaskRepository>;
} // namespace netdisk::repository
