#include "netdisk-cpp/controller/websocket/Controller.hpp"
#include "netdisk-cpp/controller/websocket/BatchUploadController.hpp"
#include "netdisk-cpp/controller/websocket/TransferTasks.hpp"
#include "netdisk-cpp/core/http/Server.hpp"

namespace netdisk::controller::websocket
{
    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts)
    {
        auto* tasks = server.getConfig().tasks_;
        if (tasks)
            server.addWebsocketHandler("/webSocket/transferTasks/websocket",
                                       std::bind_front(transferTasks, tasks));
        auto byOwner = [&server](std::string_view path, auto handler)
        {
            server.addWebsocketHandler(
                path, [handler = std::move(handler)](core::websocket::Socket& socket,
                                                     const core::websocket::Identity& identity)
                { return handler(socket, identity.owner_); });
        };
        byOwner("/webSocket/downloadAndExtract/{server}/{session}/websocket",
                std::bind_front(downloadAndExtract, tasks, true));
        byOwner("/webSocket/downloadAndExtract/websocket",
                std::bind_front(downloadAndExtract, tasks, false));
        using enum BatchUploadTransport;
        byOwner("/webSocket/batchUploadFiles/{server}/{session}/websocket",
                std::bind_front(batchUploadFiles, tasks, receipts, sockjs));
        byOwner("/webSocket/batchUploadFiles/websocket",
                std::bind_front(batchUploadFiles, tasks, receipts, raw));
        byOwner("/webSocket/batchUploadFiles/receivedFiles",
                std::bind_front(batchUploadFiles, tasks, receipts, forwarder));
    }
} // namespace netdisk::controller::websocket
