#pragma once

#include "netdisk-cpp/controller/http/Controller.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"

#include <memory>

namespace netdisk::service::http
{
    class BatchUploadReceipts;
}

namespace netdisk::controller::http3
{
    void registerAll(core::http3::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts = {},
                     http::SharedDownloads shared = {});
} // namespace netdisk::controller::http3
