#pragma once

#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"

#include <boost/asio/random_access_file.hpp>

namespace netdisk::service::transfer
{
    struct FileDeltaQuery
    {
            std::string path_, version_;
            std::uint64_t basis_size_{};
            std::string signatures_;
    };
    struct FileDeltaReply
    {
            std::string version_;
            std::uint64_t size_{};
            std::string instructions_;
            std::string reason_;
            std::uint64_t scanned_{}, exchange_{};
    };
    auto planDownload(boost::asio::random_access_file& handle, const FileDeltaQuery& query,
                      std::stop_token stop) -> FileDeltaReply;
    auto downloadSlices(const FileDeltaReply& reply, std::uint64_t basis,
                        std::string* reason = nullptr) -> utils::delta::DeltaPlan;
} // namespace netdisk::service::transfer
