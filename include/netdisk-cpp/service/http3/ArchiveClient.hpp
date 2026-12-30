#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"
#include "netdisk-cpp/service/http3/Attempt.hpp"

#include <cstdint>
#include <memory>
#include <string>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::http3
{
    struct DownloadSession;

    auto extractArchive(transfer::ArchiveTransfer& transfer, const std::string& token,
                        std::shared_ptr<DownloadSession>& session, std::uint16_t port,
                        Attempt& attempt) -> boost::cobalt::task<client::ExtractionResult>;

    auto downloadArchive(transfer::ArchiveTransfer& transfer, const std::string& token,
                         std::shared_ptr<DownloadSession>& session, std::uint16_t port,
                         Attempt& attempt) -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::http3
