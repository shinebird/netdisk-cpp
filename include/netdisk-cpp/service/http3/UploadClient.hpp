#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"
#include "netdisk-cpp/service/http3/Attempt.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::http3
{
    struct UploadSession;

    [[nodiscard]] auto makeUploadSession() -> std::shared_ptr<UploadSession>;

    // Discovers the peer's HTTP/3 UDP port when capabilities.http3.upload == true.
    auto discoverUploadPort(const client::ClientOptions& options, const std::string& token,
                            std::shared_ptr<UploadSession>& session)
        -> boost::cobalt::task<std::optional<std::uint16_t>>;

    auto upload(transfer::Transfer& transfer, const client::Request& request,
                const std::string& token, std::shared_ptr<UploadSession>& session,
                std::uint16_t port, Attempt& attempt) -> boost::cobalt::task<client::Result>;

    auto lookupArchive(const client::ClientOptions& options, const std::string& token,
                       const std::string& id, std::shared_ptr<UploadSession>& session,
                       std::uint16_t port, Attempt& attempt)
        -> boost::cobalt::task<transfer::ArchiveStatus>;

    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token,
                       std::shared_ptr<UploadSession>& session, std::uint16_t port,
                       Attempt& attempt) -> boost::cobalt::task<client::ArchiveUploadResult>;
} // namespace netdisk::service::http3
