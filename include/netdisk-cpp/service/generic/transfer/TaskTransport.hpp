#pragma once
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"

#include "netdisk-cpp/service/generic/transfer/TaskManagement.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskNaming.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <stdexcept>

#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    enum class TaskAction
    {
        start,
        list,
        status,
        verify,
        stop
    };
    struct TaskCapabilities
    {
            struct Profile
            {
                    std::string method_, codec_;
                    int min_, max_;
            };
            bool task_list_websocket_{};
            bool naming_{}, rate_limit_{};
            bool archive_tree_{};
            bool linked_push_{}, linked_pull_{};
            bool skip_push_{}, skip_pull_{}, skip_identical_{}, overwrite_if_different_{};
            std::size_t management_limit_{};
            bool upload_{}, extract_{}, grpc_upload_{}, pull_{}, grpc_pull_{},
                verified_https_upload_{}, outbound_{};
            std::vector<Profile> profiles_;
    };
    // A definitive refusal differs from a lost reply after a start request.
    struct TaskRefused : std::runtime_error
    {
            using runtime_error::runtime_error;
    };
    struct TaskUnavailable : std::runtime_error
    {
            using runtime_error::runtime_error;
    };
    using TaskList = std::vector<TaskSnapshot>;

    PRO_DEF_MEM_DISPATCH(QueryTaskFeatures, features);
    PRO_DEF_MEM_DISPATCH(RenameTask, rename);
    PRO_DEF_MEM_DISPATCH(SetTaskRate, setRate);
    PRO_DEF_MEM_DISPATCH(ManageTasks, manage);
    PRO_DEF_MEM_DISPATCH(PreflightTask, preflight);
    PRO_DEF_MEM_DISPATCH(CallTask, call);
    struct TaskTransport
        : pro::facade_builder::add_convention<QueryTaskFeatures,
                                              boost::cobalt::task<TaskCapabilities>()>::
              add_convention<SetTaskRate,
                             boost::cobalt::task<TaskSnapshot>(const TaskRateRequest&)>::
                  add_convention<RenameTask,
                                 boost::cobalt::task<TaskSnapshot>(const RenameTaskRequest&)>::
                      add_convention<ManageTasks, boost::cobalt::task<TaskManagementResults>(
                                                      const TaskManagementRequest&)>::
                          add_convention<PreflightTask,
                                         boost::cobalt::task<PreflightReport>(const TaskRequest&,
                                                                              const std::string&)>::
                              add_convention<CallTask, boost::cobalt::task<TaskList>(
                                                           TaskAction, const TaskRequest&)>::build
    {
    };
    using TaskChannel = pro::proxy<TaskTransport>;
} // namespace netdisk::service::transfer
