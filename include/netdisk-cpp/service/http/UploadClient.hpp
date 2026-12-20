#pragma once
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

namespace netdisk::service::http
{
    auto login(const client::ClientOptions& options, const std::string& password)
        -> boost::cobalt::task<std::string>;
    auto upload(transfer::Transfer& transfer, const client::Request& request,
                const std::string& token) -> boost::cobalt::task<client::Result>;
} // namespace netdisk::service::http
