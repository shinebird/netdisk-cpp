#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <string>

namespace file_tests
{
    void reject(netdisk::transfer::v1::Transfer::Stub& stub, const std::string& header,
                grpc::StatusCode expected, const std::string& path = "relative",
                bool duplicate = false);
    void exercise(netdisk::transfer::v1::Transfer::Stub& stub,
                  netdisk::core::work::WorkManager& workers, boost::asio::any_io_executor executor);
    void compare(netdisk::transfer::v1::Transfer::Stub& stub, const std::string& header);
    void stall(netdisk::transfer::v1::Transfer::Stub& stub, const std::string& header);
} // namespace file_tests
