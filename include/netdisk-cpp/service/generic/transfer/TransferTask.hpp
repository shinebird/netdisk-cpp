#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <boost/lockfree/spsc_value.hpp>

namespace netdisk::service::transfer
{
    enum class PeerProtocol : std::uint8_t
    {
        https,
        grpc
    };
    enum class UploadMode : std::uint8_t
    {
        legacy_https,
        verified_https,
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

    auto taskName(TaskKind kind) -> std::string_view;
    auto stateName(TaskState state) -> std::string_view;
    auto validTaskId(std::string_view id) -> bool;

    constexpr auto isJavaArchive(std::string_view method, std::string_view codec) -> bool
    {
        return method == "tar" || method == "xz" || method == "zstd" || method == "gzip" ||
               method == "bzip2" || (method == "zip" && codec == "deflate");
    }

    struct TaskRequest
    {
            TaskKind kind_{};
            std::string id_, destination_, source_, receipt_id_;
            std::vector<std::string> paths_;
            std::string host_, username_, token_, method_, codec_;
            int level_{};
            PeerProtocol peer_protocol_{PeerProtocol::https};
            std::uint32_t peer_grpc_port_{};
            std::optional<std::uint32_t> pull_port_, verified_https_port_;
            bool java_compatible_{};
            auto uploadMode() const -> UploadMode
            {
                if (peer_protocol_ == PeerProtocol::grpc)
                    return UploadMode::grpc;
                return verified_https_port_ ? UploadMode::verified_https : UploadMode::legacy_https;
            }
            std::string expected_;
            void setPullLevel(std::optional<int> level);
            bool confirmed_{};
            std::string proxy_type_, proxy_host_, proxy_username_, proxy_password_;
            std::uint32_t proxy_port_{};
    };

    struct TransferFile
    {
            std::string name_;
            std::int64_t size_;
            std::uint64_t id_;
            std::atomic_uint64_t written_{};
    };

    struct ArchiveCheck;
    struct TaskSession
    {
            std::atomic_bool running_{};
            std::stop_source stop_;
            // Only the owning registry strand samples this single-producer channel.
            boost::lockfree::spsc_value<std::shared_ptr<TransferFile>,
                                        boost::lockfree::allow_multiple_reads<true>>
                file_;
            std::atomic_uint64_t total_{}, extra_bytes_{}, completed_{};
            std::atomic_int64_t count_{-1};
            std::atomic_int64_t received_{};
            // Accessed by the task's execution strand, including the final response reader.
            std::shared_ptr<ArchiveCheck> check_;
            bool recovered_{};
            bool sending_end_{}, confirmed_{}, rejected_{}, publication_uncertain_{};
            bool digest_verified_{}, digest_mismatch_{};
            std::optional<ArchiveReceipt> receipt_;
            std::optional<std::uint64_t> published_;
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
            bool confirmed_{};
            std::optional<ArchiveReceipt> receipt_;
            std::optional<std::uint64_t> published_;
    };
} // namespace netdisk::service::transfer
