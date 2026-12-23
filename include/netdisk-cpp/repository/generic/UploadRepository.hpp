#pragma once

#include "netdisk-cpp/repository/generic/FileDeltaRecord.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <proxy/proxy.h>

namespace netdisk::repository
{
    struct UploadRecord
    {
            std::string id_, request_, directory_, name_, expected_, prefix_, identity_, stamp_,
                original_, state_;
            std::int64_t owner_{}, created_{}, expires_{}, committed_{};
            std::uint64_t size_{}, offset_{}, generation_{};
            bool confirmed_{};
            std::string digest_;
            // Only populated while a worker is replaying the persisted prefix.
            std::uint64_t verified_{};
            FileDeltaRecord delta_;
    };

    struct UploadPage
    {
            std::vector<UploadRecord> items_;
            std::string next_;
    };

    struct UploadLimits
    {
            std::int64_t total_count_{64}, owner_count_{8};
            std::uint64_t total_bytes_{256ULL << 30}, owner_bytes_{64ULL << 30};
    };

    PRO_DEF_MEM_DISPATCH(FindUpload, find);
    PRO_DEF_MEM_DISPATCH(FindUploadByRequest, findByRequest);
    PRO_DEF_MEM_DISPATCH(PageUploads, page);
    PRO_DEF_MEM_DISPATCH(PendingUploads, pending);
    PRO_DEF_MEM_DISPATCH(FitsUpload, fits);
    PRO_DEF_MEM_DISPATCH(InsertUpload, insert);
    PRO_DEF_MEM_DISPATCH(SaveUpload, save);
    PRO_DEF_MEM_DISPATCH(PurgeUploads, purge);

    using UploadLookup = std::optional<UploadRecord>(std::int64_t, const std::string&);

    struct UploadRepository
        : pro::facade_builder::add_convention<FindUpload, UploadLookup>::
              add_convention<FindUploadByRequest, UploadLookup>::add_convention<
                  PageUploads,
                  UploadPage(std::int64_t, const std::string&, const std::string&, unsigned)>::
                  add_convention<PendingUploads, std::vector<UploadRecord>(bool, std::int64_t)>::
                      add_convention<FitsUpload,
                                     bool(std::int64_t, std::uint64_t, const UploadLimits&)>::
                          add_convention<InsertUpload, void(const UploadRecord&)>::
                              add_convention<SaveUpload, void(const UploadRecord&)>::add_convention<
                                  PurgeUploads, void(std::int64_t)>::build
    {
    };
    using UploadStore = pro::proxy<UploadRepository>;
} // namespace netdisk::repository
