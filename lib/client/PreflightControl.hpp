#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"

namespace netdisk::client
{
    using PreflightAction =
        std::function<boost::cobalt::task<service::transfer::PreflightReport>(const std::string&)>;
    auto controlledPreflight(const ClientOptions& options, const std::string& token,
                             std::string kind, PreflightAction operation,
                             service::transfer::PreflightSession* parent = nullptr)
        -> boost::cobalt::task<service::transfer::PreflightReport>;
} // namespace netdisk::client
