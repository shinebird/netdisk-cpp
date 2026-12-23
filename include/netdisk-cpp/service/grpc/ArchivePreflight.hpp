#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

namespace netdisk::service::grpc
{

    using WireDigests =
        google::protobuf::RepeatedPtrField<netdisk::transfer::v1::ArchiveContentDigest>;
    void encodeDigests(const transfer::Digests&, WireDigests&);
    auto decodeDigests(const WireDigests&) -> transfer::Digests;
    void encodeProgress(const transfer::PreflightProgress& r,
                        netdisk::transfer::v1::ArchivePreflightStatus& o);
    auto decodeProgress(const netdisk::transfer::v1::ArchivePreflightStatus& o)
        -> transfer::PreflightProgress;
    auto preflightControl(const client::ClientOptions& options, const std::string& token,
                          std::string_view action, const std::string& value)
        -> boost::cobalt::task<std::optional<transfer::PreflightProgress>>;
    auto preflightClient(const client::ClientOptions& options, const std::string& token)
        -> std::unique_ptr<transfer::RemotePreflight>;
    void encodeReport(const transfer::PreflightReport& r,
                      netdisk::transfer::v1::ArchivePreflightReport& o);
    auto decodeReport(const netdisk::transfer::v1::ArchivePreflightReport& o)
        -> transfer::PreflightReport;
    void encodeEntries(
        const transfer::Manifest& m,
        google::protobuf::RepeatedPtrField<netdisk::transfer::v1::ArchiveManifestEntry>& a);
    auto decodeEntries(
        const google::protobuf::RepeatedPtrField<netdisk::transfer::v1::ArchiveManifestEntry>& a)
        -> transfer::Manifest;
} // namespace netdisk::service::grpc
