#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"

#include <memory>

namespace netdisk::service::transfer
{
    class ArchiveReader
    {
            std::stop_source producer_;
            std::shared_ptr<utils::compression::ArchiveStream> stream_;
            std::stop_callback<std::function<void()>> cancel_;

        public:
            ArchiveReader(ArchivePlan plan, const core::work::WorkPermit& permit,
                          const boost::cobalt::executor& executor, std::stop_token stop);
            ~ArchiveReader();
            auto read(std::span<char> data) -> boost::cobalt::task<std::size_t>;
    };
} // namespace netdisk::service::transfer
