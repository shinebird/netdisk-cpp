#include "netdisk-cpp/controller/websocket/Controller.hpp"
#include "netdisk-cpp/controller/websocket/BatchUploadController.hpp"
#include "netdisk-cpp/core/http/Server.hpp"

namespace netdisk::controller::websocket
{
    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts)
    {
        auto* tasks = server.getConfig().tasks_;
        server.addWebsocketHandler("/webSocket/downloadAndExtract/{server}/{session}/websocket",
                                   std::bind_front(downloadAndExtract, tasks, true));
        server.addWebsocketHandler("/webSocket/downloadAndExtract/websocket",
                                   std::bind_front(downloadAndExtract, tasks, false));
        using enum BatchUploadTransport;
        server.addWebsocketHandler("/webSocket/batchUploadFiles/{server}/{session}/websocket",
                                   std::bind_front(batchUploadFiles, tasks, receipts, sockjs));
        server.addWebsocketHandler("/webSocket/batchUploadFiles/websocket",
                                   std::bind_front(batchUploadFiles, tasks, receipts, raw));
        server.addWebsocketHandler("/webSocket/batchUploadFiles/receivedFiles",
                                   std::bind_front(batchUploadFiles, tasks, receipts, forwarder));
    }
} // namespace netdisk::controller::websocket
