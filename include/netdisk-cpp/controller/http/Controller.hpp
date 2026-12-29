#pragma once

#include <memory>

namespace netdisk::service::http
{
    class ArchiveTickets;
    class BatchUploadReceipts;
    class FileDownloads;
} // namespace netdisk::service::http

namespace netdisk::core::http
{
    class Server;
}

namespace netdisk::controller::http
{
    struct SharedDownloads
    {
            std::shared_ptr<service::http::FileDownloads> files_;
            std::shared_ptr<service::http::ArchiveTickets> tickets_;
    };

    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts,
                     SharedDownloads shared = {});
} // namespace netdisk::controller::http
