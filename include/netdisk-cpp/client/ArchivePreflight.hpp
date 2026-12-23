#pragma once

#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

namespace netdisk::client
{
    auto inspectUpload(const ClientOptions& options, core::work::WorkManager& workers,
                       std::string secret, const ArchiveUploadRequest& request)
        -> boost::cobalt::task<service::transfer::PreflightReport>;
    auto inspectDownload(const ClientOptions& options, core::work::WorkManager& workers,
                         std::string secret, const DownloadRequest& request, bool extract)
        -> boost::cobalt::task<service::transfer::PreflightReport>;
    auto inspectPeer(core::work::WorkManager& workers, const utils::ssl::TrustStore& trust,
                     bool verify, bool allow, service::transfer::TaskRequest input,
                     std::stop_token stop, service::transfer::PreflightSession& progress)
        -> boost::cobalt::task<service::transfer::PreflightReport>;
} // namespace netdisk::client
