#pragma once
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

namespace netdisk::service::transfer
{
    auto runUpload(Transport transport, Transfer& transfer, const client::Request& request)
        -> boost::cobalt::task<client::Result>;
}
