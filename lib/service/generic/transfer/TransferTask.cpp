#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <array>

namespace netdisk::service::transfer
{
    auto taskName(TaskKind kind) -> std::string_view
    {
        return kind == TaskKind::batch_upload ? "BATCH_UPLOAD" : "DOWNLOAD_AND_EXTRACT";
    }

    auto stateName(TaskState state) -> std::string_view
    {
        constexpr std::array names{"QUEUED", "RUNNING", "STOPPING", "SUCCEEDED",
                                   "FAILED", "STOPPED", "UNCERTAIN"};
        return names[static_cast<unsigned>(state)];
    }

    auto validTaskId(std::string_view id) -> bool
    {
        return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
    }
} // namespace netdisk::service::transfer
