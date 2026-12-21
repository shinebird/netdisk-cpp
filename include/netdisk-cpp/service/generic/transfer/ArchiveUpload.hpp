#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    struct ArchiveUploadHeader
    {
            std::string directory_, method_, codec_;
            std::optional<int> level_;
            bool confirmed_{};
    };
    struct ArchiveReceipt
    {
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string digest_;
    };
    struct PartialPublication : std::runtime_error
    {
            explicit PartialPublication(std::uint64_t count)
                : std::runtime_error("Partial archive publication"), published_(count)
            {
            }
            std::uint64_t published_;
    };
    class ArchiveBuffer;
    class ArchiveReceiver
    {
            ArchiveBuffer& input_;
            std::uint64_t received_{};

        public:
            explicit ArchiveReceiver(ArchiveBuffer& input) : input_(input) {}
            auto received() const -> std::uint64_t { return received_; }
            auto append(std::uint64_t offset, std::span<const char> data)
                -> boost::cobalt::task<bool>;
    };

    // A normal return supplies the digest only after the HTTP terminator or RPC half-close.
    PRO_DEF_MEM_DISPATCH(ReadArchiveUpload, receive);
    struct ArchiveUploadSource
        : pro::facade_builder::add_convention<ReadArchiveUpload, boost::cobalt::task<std::string>(
                                                                     ArchiveReceiver&)>::build
    {
    };
    auto receiveArchive(core::work::WorkManager& workers, const ArchiveUploadHeader& header,
                        pro::proxy_view<ArchiveUploadSource> source, std::stop_token stop)
        -> boost::cobalt::task<ArchiveReceipt>;
} // namespace netdisk::service::transfer
