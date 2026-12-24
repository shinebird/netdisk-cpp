#pragma once
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

namespace netdisk::service::http
{
    struct UploadSession;
    auto login(const client::ClientOptions& options, const std::string& password)
        -> boost::cobalt::task<std::string>;
    auto lookupArchive(const client::ClientOptions& options, const std::string& token,
                       const std::string& id) -> boost::cobalt::task<transfer::ArchiveStatus>;
    auto sendTaskArchive(const client::ClientOptions& options,
                         const client::ArchiveUploadRequest& request, const std::string& token,
                         const core::work::WorkPermit& permit,
                         std::shared_ptr<transfer::TaskSession> task) -> boost::cobalt::task<void>;
    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token)
        -> boost::cobalt::task<client::ArchiveUploadResult>;
    auto upload(transfer::Transfer& transfer, const client::Request& request,
                const std::string& token, std::shared_ptr<UploadSession>& session)
        -> boost::cobalt::task<client::Result>;
} // namespace netdisk::service::http
