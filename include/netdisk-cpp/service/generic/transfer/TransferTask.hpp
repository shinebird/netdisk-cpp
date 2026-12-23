#pragma once

#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/service/generic/network/tcp/OutboundOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimiter.hpp"

#include "netdisk-cpp/repository/generic/TransferTaskRecord.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <boost/cobalt/task.hpp>
#include <boost/lockfree/spsc_value.hpp>

namespace netdisk::service::transfer
{
    using repository::PeerProtocol;
    enum class UploadMode : std::uint8_t
    {
        legacy_https,
        verified_https,
        grpc
    };
    using repository::TaskKind;
    using repository::TaskState;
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
            std::optional<std::uint64_t> limit_;
            TaskKind kind_{};
            std::string id_, destination_, source_, receipt_id_;
            std::string display_name_;
            std::vector<std::string> paths_;
            std::optional<std::string> base_path_;
            utils::compression::ArchiveLinks links_{};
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
            auto validArchiveTree() const -> bool;
            void setPullLevel(std::optional<int> level);
            utils::compression::ArchiveConflictPolicy conflict_{};
            bool compare_content_{};
            bool incremental_{}, delta_{};
            bool resume_{};
            std::string resume_id_, previous_task_, resume_fingerprint_;
            repository::ArchiveResumeStore archive_store_;
            std::int64_t resume_owner_{};

            std::string proxy_type_, proxy_host_, proxy_username_, proxy_password_;
            std::uint32_t proxy_port_{};
            std::optional<unsigned> hello_bytes_;
            auto outbound() const -> generic::network::tcp::OutboundOptions;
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
            std::atomic_uint64_t held_files_{}, held_bytes_{};
            std::atomic<const char*> delta_phase_{nullptr};
            void deltaProgress(std::string_view phase)
            {
                for (auto name : {"scanning", "comparing", "signing", "matching", "sealing",
                                  "sending", "rebuilding", "verifying", "publishing"})
                    if (phase == name)
                    {
                        delta_phase_ = name;
                        return;
                    }
            }
            std::stop_source stop_;
            TransferFlow flow_;
            std::shared_ptr<RatePolicy> policy_ = std::make_shared<RatePolicy>();
            bool local_{};
            // Only the owning registry strand samples this single-producer channel.
            boost::lockfree::spsc_value<std::shared_ptr<TransferFile>,
                                        boost::lockfree::allow_multiple_reads<true>>
                file_;
            std::atomic_uint64_t total_{}, extra_bytes_{}, completed_{}, skipped_files_{},
                skipped_bytes_{}, compared_{};
            std::atomic_int64_t count_{-1};
            std::atomic_int64_t received_{};
            // Accessed by the task's execution strand, including the final response reader.
            std::shared_ptr<ArchiveCheck> check_;
            std::function<boost::cobalt::task<void>(const ArchiveReceipt&)> prepare_commit_;
            bool recovered_{};
            bool sending_end_{}, confirmed_{}, rejected_{}, publication_uncertain_{};
            bool digest_verified_{}, digest_mismatch_{};
            std::optional<ArchiveReceipt> receipt_;
            std::optional<std::uint64_t> published_;
    };

    using repository::TaskSnapshot;
} // namespace netdisk::service::transfer
