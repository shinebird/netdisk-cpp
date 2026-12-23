#pragma once

#include "netdisk-cpp/repository/generic/ArchiveReceipt.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"

#include <optional>

namespace netdisk::repository
{
    auto newTaskInstance() -> std::string;

    enum class PeerProtocol : std::uint8_t
    {
        https,
        grpc
    };
    enum class TaskKind : std::uint8_t
    {
        download_and_extract,
        batch_upload
    };
    enum class TaskState : std::uint8_t
    {
        queued,
        running,
        stopping,
        succeeded,
        failed,
        stopped,
        uncertain
    };

    struct TaskSnapshot
    {
            std::string receipt_id_;
            bool recovered_{};
            std::string id_;
            TaskKind kind_{};
            TaskState state_{};
            std::int64_t created_{}, started_{}, finished_{};
            std::string error_, file_;
            std::uint64_t written_{}, files_{}, transferred_{}, processed_{};
            std::optional<std::uint64_t> size_, count_, received_;
            std::optional<PeerProtocol> peer_protocol_, pull_protocol_;
            bool digest_verified_{}, verified_https_{};
            utils::compression::ArchiveConflictPolicy conflict_{};
            std::optional<ArchiveReceipt> receipt_;
            std::optional<utils::compression::ArchiveSkipStats> skipping_;
            std::optional<std::uint64_t> compared_;
            std::optional<std::uint64_t> published_;
            bool restored_{}, progress_incomplete_{};
            std::optional<bool> can_verify_;
            std::string instance_id_;
            bool hidden_{};
            std::string display_name_;
            std::uint32_t name_version_{};
            std::uint64_t limit_{}, effective_limit_{}, throttle_wait_ms_{};
            std::uint32_t limit_version_{};
            bool rate_limited_{};
            std::string proxy_type_, delta_phase_;
            std::string resume_id_, previous_task_, resume_fingerprint_;
            std::uint64_t retained_files_{}, retained_bytes_{};
            bool can_resume_{};

            std::optional<unsigned> hello_bytes_;
            auto operator==(const TaskSnapshot&) const -> bool = default;
    };

    enum class TaskPhase : std::uint8_t
    {
        accepted,
        executing,
        commit_ready,
        finished
    };

    struct TaskCheck
    {
            std::uint16_t port_{};
            std::string fingerprint_;
            ArchiveReceipt expected_;
    };

    struct TransferTaskRecord
    {
            std::int64_t owner_{}, sequence_{}, revision_{}, expires_{};
            TaskPhase phase_{};
            TaskSnapshot info_;
            std::optional<TaskCheck> check_;
    };
} // namespace netdisk::repository
