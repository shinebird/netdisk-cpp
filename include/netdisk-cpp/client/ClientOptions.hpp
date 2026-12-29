#pragma once

#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/repository/generic/FileDeltaRecord.hpp"

#include "netdisk-cpp/service/generic/network/tcp/OutboundOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimiter.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace netdisk::service::transfer
{
    struct PreflightProgress;
}
namespace netdisk::service::transfer
{
    class IncrementalPlan;
}
namespace netdisk::client
{
    enum class Protocol
    {
        http,
        grpc,
        http3,
        http3_auto
    };
    enum class ResumeMode
    {
        automatic,
        required,
        off
    };
    enum class Action
    {
        upload,
        resume,
        status,
        abort
    };
    struct Progress
    {
            std::string phase_, task_, name_;
            std::uint64_t sent_{}, confirmed_{}, size_{};
            bool unknown_size_{};
            bool archive_upload_{};
            std::uint64_t files_{}, source_bytes_{};
            bool extracting_{};
            std::string receipt_id_, archive_digest_;
            std::uint64_t directories_{};
            std::optional<utils::compression::ArchiveSkipStats> skipping_;
            std::optional<std::uint64_t> compared_;
            repository::FileDeltaRecord delta_;
    };
    struct ClientOptions
    {
            std::string server_, username_;
            std::uint16_t grpc_port_{};
            std::uint16_t http3_port_{};
            std::size_t http3_max_packet_{1452UZ};
            std::string http3_uso_{"auto"};
            Protocol protocol_ = Protocol::http;
            ResumeMode mode_ = ResumeMode::automatic;
            std::filesystem::path state_dir_;
            std::stop_token stop_;
            std::function<void(const Progress&)> progress_;
            utils::ssl::TrustStore trust_;
            service::generic::network::tcp::OutboundOptions outbound_;
            std::function<void(const service::transfer::PreflightProgress&)> preflight_progress_;
            bool compare_content_{};
            std::string resume_id_, resume_policy_;
            bool recovering_{};
            repository::ArchiveResumeStore archive_store_;
            std::int64_t resume_owner_{};
            std::optional<std::uint64_t> limit_;
            service::transfer::TransferFlow flow_;
    };
    struct ArchiveUploadRequest
    {
            std::vector<std::filesystem::path> sources_;
            std::string directory_, method_, codec_;
            std::optional<int> level_;
            utils::compression::ArchiveConflictPolicy conflict_{};
            std::optional<std::filesystem::path> base_path_;
            utils::compression::ArchiveLinks links_{};
            bool incremental_{}, delta_{};
            std::shared_ptr<service::transfer::IncrementalPlan> plan_;
    };
    struct ArchiveUploadResult
    {
            std::string method_, codec_, sha256_;
            int level_{};
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string receipt_id_;
            bool recovered_{};
            std::optional<utils::compression::ArchiveLinkStats> links_;
            std::optional<utils::compression::ArchiveSkipStats> skipped_;
            std::optional<utils::compression::ArchiveIncrementalStats> incremental_;
    };
    struct Request
    {
            Action action_ = Action::upload;
            std::filesystem::path source_;
            std::string directory_, task_, upload_id_;
            bool confirmed_{};
            bool delta_{};
    };
    struct Result
    {
            std::string state_, task_, upload_id_, directory_, name_, sha256_;
            std::uint64_t offset_{}, size_{};
            std::int64_t committed_at_{};
            repository::FileDeltaRecord delta_;
    };
} // namespace netdisk::client
