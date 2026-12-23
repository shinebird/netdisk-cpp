#pragma once

#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

namespace netdisk::client
{
    auto archiveControl(const ClientOptions&, std::string secret, std::string_view action)
        -> boost::cobalt::task<service::transfer::IncrementalFrame>;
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
    auto planUpload(const ClientOptions& options, core::work::WorkManager& workers,
                    const std::string& token, ArchiveUploadRequest& request)
        -> boost::cobalt::task<void>;
    auto planDownload(const ClientOptions& options, core::work::WorkManager& workers,
                      const std::string& token, DownloadRequest& request)
        -> boost::cobalt::task<void>;
} // namespace netdisk::client
