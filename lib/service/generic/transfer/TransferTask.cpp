#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <algorithm>
#include <array>

namespace netdisk::service::transfer
{
    auto TaskRequest::validArchiveTree() const -> bool
    {
        if (!utils::compression::validConflictPolicy(conflict_, links_))
            return false;
        if (conflict_ == utils::compression::ArchiveConflictPolicy::skip &&
            (java_compatible_ || (!pull_port_ && (kind_ != TaskKind::batch_upload ||
                                                  uploadMode() == UploadMode::legacy_https))))
            return false;
        if (links_ != utils::compression::ArchiveLinks::off &&
            !utils::compression::supportsLinks(method_))
            return false;
        if (!base_path_ && links_ == utils::compression::ArchiveLinks::off)
            return true;
        if (java_compatible_ || (!pull_port_ && (kind_ != TaskKind::batch_upload ||
                                                 uploadMode() == UploadMode::legacy_https)))
            return false;
        // Only the source machine interprets a path in its own filesystem namespace.
        const auto valid = [](std::string_view value)
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        };
        return (!base_path_ || valid(*base_path_)) && !paths_.empty() &&
               paths_.size() <= archive_tree_selections && std::ranges::all_of(paths_, valid);
    }

    void TaskRequest::setPullLevel(std::optional<int> level)
    {
        const auto* profile = utils::compression::findProfile(method_, codec_);
        level_ = level.value_or(profile ? profile->default_level_ : 0);
    }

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
