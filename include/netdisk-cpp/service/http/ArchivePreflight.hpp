#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"

#include <boost/json.hpp>

namespace netdisk::service::http
{
    auto preflightClient(const client::ClientOptions& options, const std::string& token)
        -> std::unique_ptr<transfer::RemotePreflight>;
    auto encodeReport(const transfer::PreflightReport& r) -> boost::json::object;
    auto decodeReport(const boost::json::object& o) -> transfer::PreflightReport;
    auto encodeEntries(const transfer::Manifest& m) -> boost::json::array;
    auto decodeEntries(const boost::json::array& a) -> transfer::Manifest;
} // namespace netdisk::service::http
