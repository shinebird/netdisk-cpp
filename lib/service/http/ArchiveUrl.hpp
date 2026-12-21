#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/http/TransferProxy.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <functional>
#include <stop_token>
#include <string_view>

namespace netdisk::service::http
{
    using ArchiveConsumer = std::function<boost::cobalt::task<void>(core::http::StreamSource)>;
    auto fetchArchive(std::string_view source, utils::ssl::ClientTLS& client,
                      const TransferProxy& proxy, std::stop_token stop, ArchiveConsumer consume)
        -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
