#pragma once

#include "netdisk-cpp/repository/generic/FileDeltaRecord.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <proxy/proxy.h>

namespace netdisk::repository
{
    struct DownloadRecord
    {
            std::string task_, server_, username_, protocol_, remote_, target_, identity_, version_,
                prefix_, expected_, digest_, state_;
            std::uint64_t size_{}, confirmed_{};
            std::uint16_t grpc_port_{};
            bool overwrite_{};
            FileDeltaRecord delta_;
            std::uint64_t limit_{};
    };

    PRO_DEF_MEM_DISPATCH(LoadDownload, load);
    PRO_DEF_MEM_DISPATCH(ListDownloads, list);
    PRO_DEF_MEM_DISPATCH(InsertDownload, insert);
    PRO_DEF_MEM_DISPATCH(SaveDownload, save);
    PRO_DEF_MEM_DISPATCH(EraseDownload, erase);

    struct DownloadRepository
        : pro::facade_builder::add_convention<LoadDownload, DownloadRecord(const std::string&)>::
              add_convention<ListDownloads, std::vector<DownloadRecord>()>::add_convention<
                  InsertDownload, void(const DownloadRecord&)>::
                  add_convention<SaveDownload, void(const DownloadRecord&)>::add_convention<
                      EraseDownload, void(const std::string&)>::build
    {
    };
    using DownloadStore = pro::proxy<DownloadRepository>;

    enum class OpenMode : std::uint8_t
    {
        existing,
        create
    };

    // A missing journal yields an empty proxy only in existing mode.
    auto openDownloadStore(const std::filesystem::path& directory, OpenMode mode) -> DownloadStore;
} // namespace netdisk::repository
