#pragma once
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

namespace netdisk::service::grpc
{
    auto upload(service::transfer::Transfer& transfer, const client::Request& request,
                const std::string& token) -> boost::cobalt::task<client::Result>;
}
