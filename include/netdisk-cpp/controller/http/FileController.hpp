#pragma once

#include "netdisk-cpp/controller/http/Macros.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/utils/url/Matches.hpp"

#include <memory>

namespace netdisk::service::http
{
    class BatchUploadReceipts;
}

namespace netdisk::controller::http
{
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(getShareableFiles);
        NETDISK_CONTROLLER_REQUEST(checkFileExists);
        NETDISK_CONTROLLER_REQUEST(batchDownloadFile);
        NETDISK_CONTROLLER_REQUEST(batchDownloadZip);
        NETDISK_CONTROLLER_REQUEST(download);
        NETDISK_CONTROLLER_REQUEST(upload);
        NETDISK_CONTROLLER_REQUEST(uploadArchive);
        NETDISK_CONTROLLER_REQUEST(writeUpload);
        NETDISK_CONTROLLER_REQUEST(batchUploadFiles,
                                   std::shared_ptr<service::http::BatchUploadReceipts> receipts);
        NETDISK_CONTROLLER_REQUEST(transferJson);
        NETDISK_CONTROLLER_REQUEST(fileIcon);
        NETDISK_CONTROLLER_REQUEST(capabilities);
    } // namespace request

    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(getShareableFiles);
        NETDISK_CONTROLLER_RESPONSE(checkFileExists);
        NETDISK_CONTROLLER_RESPONSE(batchDownloadFile);
        NETDISK_CONTROLLER_RESPONSE(download);
        NETDISK_CONTROLLER_RESPONSE(downloadArchive);
        NETDISK_CONTROLLER_RESPONSE(upload);
        NETDISK_CONTROLLER_RESPONSE(uploadArchive);
        NETDISK_CONTROLLER_RESPONSE(resumableUpload);
        NETDISK_CONTROLLER_RESPONSE(batchUploadFiles);
        NETDISK_CONTROLLER_RESPONSE(downloadAndExtract);
        NETDISK_CONTROLLER_RESPONSE(loginUploadPeer);
        NETDISK_CONTROLLER_RESPONSE(sendBatchUpload);
        NETDISK_CONTROLLER_RESPONSE(stopTransfer);
        NETDISK_CONTROLLER_RESPONSE(fileIcon);
        NETDISK_CONTROLLER_RESPONSE(capabilities);
    } // namespace response
} // namespace netdisk::controller::http
