#pragma once

#include "netdisk-cpp/core/http/Types.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"

namespace netdisk::service::transfer
{
    class TransferTaskService;
}

namespace netdisk::controller::websocket
{
    enum class BatchUploadTransport : std::uint8_t
    {
        sockjs,
        raw,
        forwarder,
    };

    auto batchUploadFiles(service::transfer::TransferTaskService* tasks,
                          std::shared_ptr<service::http::BatchUploadReceipts> receipts,
                          BatchUploadTransport transport, core::http::WebsocketType& socket,
                          std::int64_t owner) -> boost::cobalt::task<void>;
} // namespace netdisk::controller::websocket
