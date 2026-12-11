#pragma once

#include "netdisk-cpp/core/http/Types.hpp"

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
    auto downloadAndExtract(bool sockjs, core::http::WebsocketType& socket, std::int64_t owner)
        -> boost::cobalt::task<void>;
    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts);
} // namespace netdisk::controller::websocket
