#pragma once

#include "netdisk-cpp/repository/generic/StoreCapabilities.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <cstdint>
#include <optional>
#include <string>

#include <proxy/proxy.h>

namespace netdisk::repository
{

    // Raw identifiers and digests. No filenames, destination paths or credentials.
    struct ArchiveReceiptRecord
    {
            std::int64_t owner_{}, created_{}, finished_{}, expires_{};
            std::string id_, fingerprint_, state_, digest_, error_;
            std::uint64_t size_{}, extracted_{}, files_{}, directories_{}, published_{};
            std::optional<utils::compression::ArchiveLinkStats> links_;
            std::optional<utils::compression::ArchiveSkipStats> skipped_;
            std::optional<utils::compression::ArchiveIncrementalStats> incremental_;
    };

    inline constexpr int archive_owner_limit = 100;
    inline constexpr int archive_total_limit = 1000;

    PRO_DEF_MEM_DISPATCH(ReceiptCapabilities, capabilities);
    PRO_DEF_MEM_DISPATCH(FindArchiveReceipt, find);
    PRO_DEF_MEM_DISPATCH(InsertArchiveReceipt, insert);
    PRO_DEF_MEM_DISPATCH(SaveArchiveReceipt, save);
    PRO_DEF_MEM_DISPATCH(RecoverArchiveReceipts, recover);
    PRO_DEF_MEM_DISPATCH(PurgeArchiveReceipts, purge);

    struct ArchiveReceiptRepository
        : pro::facade_builder::add_convention<ReceiptCapabilities,
                                              StoreCapabilities() const noexcept>::
              add_convention<FindArchiveReceipt,
                             std::optional<ArchiveReceiptRecord>(std::int64_t, const std::string&,
                                                                 std::int64_t)>::
                  add_convention<InsertArchiveReceipt,
                                 std::optional<std::string>(const ArchiveReceiptRecord&)>::
                      add_convention<SaveArchiveReceipt,
                                     void(const ArchiveReceiptRecord&, const std::string&)>::
                          add_convention<RecoverArchiveReceipts, void(std::int64_t, std::int64_t)>::
                              add_convention<PurgeArchiveReceipts, void(std::int64_t)>::build
    {
    };
    using ArchiveReceiptStore = pro::proxy<ArchiveReceiptRepository>;
} // namespace netdisk::repository
