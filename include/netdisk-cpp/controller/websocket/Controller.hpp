#pragma once

#include <memory>

namespace netdisk::service::http
{
    class BatchUploadReceipts;
}

namespace netdisk::core::http
{
    class Server;
}

namespace netdisk::controller::websocket
{
    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts);
}
