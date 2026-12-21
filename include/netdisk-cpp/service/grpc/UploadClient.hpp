#pragma once
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

#include <memory>

namespace netdisk::service::grpc
{
    struct UploadSession;
    auto upload(service::transfer::Transfer& transfer, const client::Request& request,
                const std::string& token, std::shared_ptr<UploadSession>& session)
        -> boost::cobalt::task<client::Result>;
} // namespace netdisk::service::grpc
