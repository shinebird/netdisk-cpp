#pragma once

#include "netdisk-cpp/controller/http/Macros.hpp"
#include "netdisk-cpp/core/http/Connection.hpp" // IWYU pragma: export

#include <memory>

namespace netdisk::service::http
{
    class BatchUploadReceipts;
    class ArchiveTickets;
    class FileDownloads;
} // namespace netdisk::service::http

namespace netdisk::controller::http
{
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(getShareableFiles);
        NETDISK_CONTROLLER_REQUEST(checkFileExists);
        NETDISK_CONTROLLER_REQUEST(batchDownloadFile);
        NETDISK_CONTROLLER_REQUEST(batchLinks);
        NETDISK_CONTROLLER_REQUEST(batchItem);
        NETDISK_CONTROLLER_REQUEST(batchDownloadZip);
        NETDISK_CONTROLLER_REQUEST(download);
        NETDISK_CONTROLLER_REQUEST(deltaDownload);
        NETDISK_CONTROLLER_REQUEST(upload);
        NETDISK_CONTROLLER_REQUEST(uploadArchive);
        NETDISK_CONTROLLER_REQUEST(writeUpload);
        NETDISK_CONTROLLER_REQUEST(batchUploadFiles,
                                   std::shared_ptr<service::http::BatchUploadReceipts> receipts);
        NETDISK_CONTROLLER_REQUEST(transferJson);
        NETDISK_CONTROLLER_REQUEST(browserDownload);
        NETDISK_CONTROLLER_REQUEST(saveFile);
        NETDISK_CONTROLLER_REQUEST(fileIcon);
        NETDISK_CONTROLLER_REQUEST(capabilities);
    } // namespace request

    auto capabilitiesJson(core::http::Config& config, bool is_admin) -> std::string;

    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(getShareableFiles);
        NETDISK_CONTROLLER_RESPONSE(checkFileExists);
        NETDISK_CONTROLLER_RESPONSE(batchDownloadFile);
        NETDISK_CONTROLLER_RESPONSE(batchLinks);
        NETDISK_CONTROLLER_RESPONSE(batchItem);
        NETDISK_CONTROLLER_RESPONSE(download);
        NETDISK_CONTROLLER_RESPONSE(deltaDownload);
        NETDISK_CONTROLLER_RESPONSE(downloadArchive);
        NETDISK_CONTROLLER_RESPONSE(integrityVerification);
        NETDISK_CONTROLLER_RESPONSE(archivePreflight);
        auto browserArchive(std::shared_ptr<service::http::ArchiveTickets> tickets, bool prepare)
            -> core::http::ResponseHandler;
        auto browserFile(std::shared_ptr<service::http::FileDownloads> files, bool prepare)
            -> core::http::ResponseHandler;
        NETDISK_CONTROLLER_RESPONSE(upload);
        NETDISK_CONTROLLER_RESPONSE(uploadArchive);
        NETDISK_CONTROLLER_RESPONSE(archiveReceipt);
        NETDISK_CONTROLLER_RESPONSE(resumableUpload);
        NETDISK_CONTROLLER_RESPONSE(batchUploadFiles);
        NETDISK_CONTROLLER_RESPONSE(downloadAndExtract);
        NETDISK_CONTROLLER_RESPONSE(loginUploadPeer);
        NETDISK_CONTROLLER_RESPONSE(sendBatchUpload);
        NETDISK_CONTROLLER_RESPONSE(stopTransfer);
        NETDISK_CONTROLLER_RESPONSE(transferTask);
        NETDISK_CONTROLLER_RESPONSE(fileIcon);
        NETDISK_CONTROLLER_RESPONSE(capabilities);
        NETDISK_CONTROLLER_RESPONSE(serverStatus);
    } // namespace response
} // namespace netdisk::controller::http
