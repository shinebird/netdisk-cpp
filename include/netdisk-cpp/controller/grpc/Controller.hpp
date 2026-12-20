#pragma once

#include "netdisk-cpp/controller/generic/security/Authentication.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <atomic>
#include <semaphore>

#include <boost/asio/any_io_executor.hpp>

#include <grpcpp/server_builder.h>

namespace netdisk::controller::grpc
{
    class TransferController final : public transfer::v1::Transfer::CallbackService
    {
        public:
            TransferController(boost::asio::any_io_executor executor,
                               security::Authentication& authentication,
                               netdisk::core::work::WorkManager& workers,
                               bool allow_upload = false);
            void setReady(bool ready) noexcept { ready_ = ready; }

            auto GetCapabilities(::grpc::CallbackServerContext* context,
                                 const transfer::v1::GetCapabilitiesRequest* request,
                                 transfer::v1::GetCapabilitiesResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto ListFiles(::grpc::CallbackServerContext* context,
                           const transfer::v1::ListFilesRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::ListFilesResponse>* override;
            auto GetFileInfo(::grpc::CallbackServerContext* context,
                             const transfer::v1::GetFileInfoRequest* request,
                             transfer::v1::GetFileInfoResponse* response)
                -> ::grpc::ServerUnaryReactor* override;

            auto DownloadFile(::grpc::CallbackServerContext* context,
                              const transfer::v1::DownloadFileRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::DownloadFileResponse>* override;

            auto UploadFile(::grpc::CallbackServerContext* context,
                            transfer::v1::UploadFileResponse* response)
                -> ::grpc::ServerReadReactor<transfer::v1::UploadFileRequest>* override;

        private:
            boost::asio::any_io_executor executor_;
            security::Authentication& authentication_;
            core::work::WorkManager& workers_;
            std::counting_semaphore<32> listings_{32};
            std::counting_semaphore<32> downloads_{32};
            std::counting_semaphore<32> uploads_{32};
            const bool allow_upload_;
            std::atomic_bool ready_{};
    };

    // The controller must outlive the server. Keep its executor running through shutdown.
    void registerAll(::grpc::ServerBuilder& builder, TransferController& controller);
} // namespace netdisk::controller::grpc
