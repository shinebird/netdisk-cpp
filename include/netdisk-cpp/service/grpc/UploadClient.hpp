#pragma once
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

#include <memory>

namespace netdisk::service::grpc
{
    struct UploadSession;
    auto sendTaskArchive(const client::ClientOptions& options,
                         const client::ArchiveUploadRequest& request, const std::string& token,
                         const core::work::WorkPermit& permit,
                         std::shared_ptr<transfer::TaskSession> task) -> boost::cobalt::task<void>;
    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token,
                       std::shared_ptr<UploadSession>& session)
        -> boost::cobalt::task<client::ArchiveUploadResult>;
    auto upload(service::transfer::Transfer& transfer, const client::Request& request,
                const std::string& token, std::shared_ptr<UploadSession>& session)
        -> boost::cobalt::task<client::Result>;
} // namespace netdisk::service::grpc
