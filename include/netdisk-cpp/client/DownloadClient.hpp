#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/client/FileReuse.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <memory>
#include <optional>
#include <vector>

namespace netdisk::service::http
{
    struct DownloadSession;
}
namespace netdisk::service::grpc
{
    struct DownloadSession;
}
namespace netdisk::service::http3
{
    struct DownloadSession;
}

namespace netdisk::service::transfer
{
    class IncrementalPlan;
}
namespace netdisk::client
{
    struct ArchiveSelection
    {
            service::transfer::ArchiveRequest request_;
            std::string name_ = "files";
    };
    struct DownloadRequest
    {
            std::string source_, task_, expected_;
            std::filesystem::path destination_;
            bool confirmed_{};
            std::optional<ArchiveSelection> archive_;
            utils::compression::ArchiveConflictPolicy archive_conflict_{};
            bool incremental_{}, delta_{};
            std::shared_ptr<service::transfer::IncrementalPlan> plan_;
            auto conflict() const -> utils::compression::ArchiveConflictPolicy
            {
                if (confirmed_ &&
                    archive_conflict_ != utils::compression::ArchiveConflictPolicy::error)
                    throw std::invalid_argument("Duplicate conflict options");
                return confirmed_ ? utils::compression::ArchiveConflictPolicy::overwrite
                                  : archive_conflict_;
            }
    };
    using DownloadResult = repository::DownloadRecord;

    struct ExtractionResult
    {
            std::string format_, filter_, sha256_;
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::optional<utils::compression::ArchiveLinkStats> links_;
            std::optional<utils::compression::ArchiveSkipStats> skipped_;
            std::optional<utils::compression::ArchiveIncrementalStats> incremental_;
    };

    // Direct links have no Netdisk session. The source is a single HTTP(S) URL.
    auto extractUrl(const ClientOptions& options, core::work::WorkManager& workers,
                    DownloadRequest request) -> boost::cobalt::task<ExtractionResult>;

    // Local management functions are synchronous. No login or network access is needed.
    auto downloads(const std::filesystem::path& directory) -> std::vector<DownloadResult>;
    auto downloadStatus(const std::filesystem::path& directory, const std::string& task)
        -> DownloadResult;
    void abortDownload(const std::filesystem::path& directory, const std::string& task);

    class DownloadClient
    {
            ClientOptions options_;
            core::work::WorkManager& workers_;
            std::string token_;
            std::shared_ptr<service::grpc::DownloadSession> grpc_;
            std::shared_ptr<service::http::DownloadSession> http_;
            std::shared_ptr<service::http3::DownloadSession> http3_;
            std::optional<std::uint16_t> http3_port_cache_;
            bool http3_probed_{};
            FileReuse reuse_;
            bool busy_{};

        public:
            DownloadClient(ClientOptions options, core::work::WorkManager& workers,
                           FileReuse reuse = {});
            DownloadClient(const DownloadClient&) = delete;
            DownloadClient& operator=(const DownloadClient&) = delete;
            auto fork(std::function<void(const Progress&)> progress) const
                -> std::unique_ptr<DownloadClient>;
            auto login(std::string password) -> boost::cobalt::task<void>;
            auto extract(DownloadRequest request) -> boost::cobalt::task<ExtractionResult>;
            auto execute(DownloadRequest request) -> boost::cobalt::task<DownloadResult>;
    };
} // namespace netdisk::client
