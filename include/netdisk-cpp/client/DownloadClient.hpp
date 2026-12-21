#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"

#include <memory>
#include <vector>

namespace netdisk::service::grpc
{
    struct DownloadSession;
}

namespace netdisk::client
{
    struct DownloadRequest
    {
            std::string source_, task_, expected_;
            std::filesystem::path destination_;
            bool confirmed_{};
    };
    using DownloadResult = repository::DownloadRecord;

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
            bool busy_{};

        public:
            DownloadClient(ClientOptions options, core::work::WorkManager& workers);
            DownloadClient(const DownloadClient&) = delete;
            DownloadClient& operator=(const DownloadClient&) = delete;
            auto login(std::string password) -> boost::cobalt::task<void>;
            auto execute(DownloadRequest request) -> boost::cobalt::task<DownloadResult>;
    };
} // namespace netdisk::client
