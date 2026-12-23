#pragma once

#include "netdisk/transfer/v1/transfer.pb.h"

#include <cstdint>
#include <string>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/random_access_file.hpp>
#include <boost/cobalt/task.hpp>

#include <grpcpp/support/status.h>

namespace netdisk::service::grpc
{
    // One open handle per RPC. Inspect it on a file worker and read it on the RPC strand.
    class Download
    {
        public:
            explicit Download(const boost::asio::any_io_executor& executor);
            auto open(const ::netdisk::transfer::v1::DownloadFileRequest& request,
                      ::netdisk::transfer::v1::DownloadHeader& header) -> ::grpc::Status;
            [[nodiscard]] auto done() const noexcept -> bool { return remaining_ == 0; }
            auto read(::netdisk::transfer::v1::DownloadChunk& chunk, std::size_t capacity)
                -> boost::cobalt::task<::grpc::Status>;
            void cancel() noexcept;
            auto verify() -> ::grpc::Status;

        private:
            boost::asio::random_access_file file_;
            std::uint64_t offset_{};
            std::uint64_t remaining_{};
            std::string version_;
    };
} // namespace netdisk::service::grpc
