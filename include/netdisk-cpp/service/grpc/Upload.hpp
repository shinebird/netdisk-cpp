#pragma once

#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

#include <cstdint>
#include <filesystem>
#include <optional>

#include <boost/asio/any_io_executor.hpp>
#include <boost/cobalt/task.hpp>

#include <grpcpp/support/status.h>

namespace netdisk::service::grpc
{
    // One RPC owns the staging file until publication or cleanup. Open, close and publish
    // run on file workers. Only the RPC strand writes, one borrowed chunk at a time.
    class Upload
    {
        public:
            auto open(const ::netdisk::transfer::v1::UploadHeader& header,
                      const boost::asio::any_io_executor& executor) -> ::grpc::Status;
            auto accept(const ::netdisk::transfer::v1::UploadFileRequest& message,
                        std::size_t max_chunk = 256U * 1024U)
                -> boost::cobalt::task<::grpc::Status>;
            auto close() -> ::grpc::Status;
            auto publish(::netdisk::transfer::v1::UploadFileResponse& response) -> ::grpc::Status;

        private:
            std::optional<utils::filesystem::TemporaryUpload> temporary_;
            std::filesystem::path target_;
            std::uint64_t expected_{};
            std::uint64_t received_{};
            bool confirmed_{};
            bool committed_{};
    };
} // namespace netdisk::service::grpc
