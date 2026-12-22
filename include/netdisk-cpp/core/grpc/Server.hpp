#pragma once

#include "netdisk-cpp/controller/grpc/Controller.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <boost/asio/ip/address.hpp>

#include <grpcpp/server.h>

namespace netdisk::core::grpc
{
    class Server
    {
        public:
            Server(boost::asio::any_io_executor executor,
                   controller::security::Authentication& authentication,
                   netdisk::core::work::WorkManager& workers,
                   service::transfer::UploadService* resumable = nullptr,
                   service::transfer::BatchDownloadService* batches = nullptr,
                   service::session::SessionService* sessions = nullptr,
                   service::transfer::TransferTaskService* tasks = nullptr,
                   std::shared_ptr<service::files::SearchBudget> searches = {});
            void start(const boost::asio::ip::address& address, std::uint16_t port,
                       const std::string& chain, const std::string& key);
            void setReady(bool ready) noexcept { controller_.setReady(ready); }
            void shutdown(std::chrono::steady_clock::time_point deadline);

        private:
            controller::grpc::TransferController controller_;
            std::unique_ptr<::grpc::Server> server_;
    };
} // namespace netdisk::core::grpc
