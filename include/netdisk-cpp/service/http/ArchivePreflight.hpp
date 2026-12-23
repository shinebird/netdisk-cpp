#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"

#include <boost/json.hpp>

namespace netdisk::service::http
{
    auto preflightId(std::string_view id, std::size_t count) -> std::string;

    auto encodeDigests(const transfer::Digests&) -> boost::json::array;
    auto decodeDigests(const boost::json::array&) -> transfer::Digests;
    auto decodeIndexes(const boost::json::array&) -> transfer::Indexes;
    auto encodeProgress(const transfer::PreflightProgress& r) -> boost::json::object;
    auto decodeProgress(const boost::json::object& o) -> transfer::PreflightProgress;
    auto preflightControl(const client::ClientOptions& options, const std::string& token,
                          std::string_view action, const std::string& value)
        -> boost::cobalt::task<std::optional<transfer::PreflightProgress>>;
    auto preflightClient(const client::ClientOptions& options, const std::string& token)
        -> std::unique_ptr<transfer::RemotePreflight>;
    auto encodeReport(const transfer::PreflightReport& r) -> boost::json::object;
    auto decodeReport(const boost::json::object& o) -> transfer::PreflightReport;
    auto encodeEntries(const transfer::Manifest& m) -> boost::json::array;
    auto decodeEntries(const boost::json::array& a) -> transfer::Manifest;
} // namespace netdisk::service::http
