#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/client/FileReuse.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"

#include <memory>
#include <optional>

namespace netdisk::service::http
{
    struct UploadSession;
}
namespace netdisk::service::grpc
{
    struct UploadSession;
}
namespace netdisk::service::http3
{
    struct UploadSession;
}

namespace netdisk::client
{
    // Serialize login and execute on the same Asio strand. Keep the client and workers alive.
    class UploadClient
    {
            ClientOptions options_;
            core::work::WorkManager& workers_;
            std::string token_;
            std::shared_ptr<service::grpc::UploadSession> grpc_;
            std::shared_ptr<service::http::UploadSession> http_;
            std::shared_ptr<service::http3::UploadSession> http3_;
            std::optional<std::uint16_t> http3_port_cache_;
            bool http3_probed_{false};
            FileReuse reuse_;
            bool busy_{};

        public:
            UploadClient(ClientOptions options, core::work::WorkManager& workers,
                         FileReuse reuse = {});
            UploadClient(const UploadClient&) = delete;
            auto operator=(const UploadClient&) -> UploadClient& = delete;
            auto fork(std::function<void(const Progress&)> progress) const
                -> std::unique_ptr<UploadClient>;
            auto login(std::string password) -> boost::cobalt::task<void>;
            auto uploadArchive(ArchiveUploadRequest request)
                -> boost::cobalt::task<ArchiveUploadResult>;
            auto receipt(std::string id) -> boost::cobalt::task<service::transfer::ArchiveStatus>;
            auto execute(Request request) -> boost::cobalt::task<Result>;
    };
} // namespace netdisk::client
