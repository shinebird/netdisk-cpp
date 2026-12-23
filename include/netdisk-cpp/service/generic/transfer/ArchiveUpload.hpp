#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveExtraction.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <optional>
#include <string>

#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    struct ArchiveUploadHeader
    {
            std::string directory_, method_, codec_;
            std::optional<int> level_;
            utils::compression::ArchiveConflictPolicy conflict_{};
            std::optional<std::string> receipt_id_;
            ArchiveReceiptService* receipts_{};
            std::int64_t owner_{};
            utils::compression::ArchiveLinks links_{};
            std::shared_ptr<IncrementalPlan> plan_;
    };
    using ArchiveUploadSource = ArchiveBodySource;
    auto receiveArchive(core::work::WorkManager& workers, const ArchiveUploadHeader& header,
                        pro::proxy_view<ArchiveUploadSource> source, std::stop_token stop)
        -> boost::cobalt::task<ArchiveReceipt>;
} // namespace netdisk::service::transfer
