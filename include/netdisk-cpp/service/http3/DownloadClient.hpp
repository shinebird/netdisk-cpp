#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"
#include "netdisk-cpp/service/http3/Attempt.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::http3
{
    struct DownloadSession;

    [[nodiscard]] auto makeDownloadSession() -> std::shared_ptr<DownloadSession>;

    // Discovers the peer's HTTP/3 UDP port via Alt-Svc and /service/capabilities.
    auto discoverDownloadPort(const client::ClientOptions& options, const std::string& token,
                              std::shared_ptr<DownloadSession>& session)
        -> boost::cobalt::task<std::optional<std::uint16_t>>;
    auto discoverPort(const client::ClientOptions& options, const std::string& token)
        -> boost::cobalt::task<std::optional<std::uint16_t>>;

    auto download(transfer::DownloadTransfer& transfer, const std::string& token,
                  std::shared_ptr<DownloadSession>& session, bool reuse, std::uint16_t port,
                  Attempt& attempt) -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::http3
