#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"

#include <memory>
#include <stop_token>

namespace netdisk::service::transfer
{
    class ArchiveUploadTransfer
    {
            struct Stats;
            std::shared_ptr<Stats> stats_;
            std::stop_source producer_;
            std::shared_ptr<utils::compression::ArchiveStream> stream_;
            std::optional<std::stop_callback<std::function<void()>>> cancel_;
            const core::work::WorkPermit& permit_;
            std::uint64_t sent_{};
            bool eof_{};
            void progress(const std::string& phase) const;

        public:
            const client::ClientOptions& options_;
            const client::ArchiveUploadRequest& request_;
            ArchivePlan plan_;
            ArchiveUploadTransfer(const client::ClientOptions& options,
                                  const client::ArchiveUploadRequest& request,
                                  const core::work::WorkPermit& permit);
            ~ArchiveUploadTransfer();
            void start(const boost::cobalt::executor& executor,
                       utils::compression::TarBlockSize block);
            void cancel();
            auto read(std::span<char> output) -> boost::cobalt::task<std::size_t>;
            auto sent() const -> std::uint64_t { return sent_; }
            void advance(std::size_t count);
            auto digest() const -> std::string;
            auto verify(const ArchiveReceipt& receipt) const -> client::ArchiveUploadResult;
    };
    PRO_DEF_MEM_DISPATCH(CallSendArchive, send);
    struct ArchiveUploadTransport
        : pro::facade_builder::add_convention<CallSendArchive, boost::cobalt::task<ArchiveReceipt>(
                                                                   ArchiveUploadTransfer&)>::build
    {
    };
    auto runArchiveUpload(const client::ClientOptions& options, core::work::WorkManager& workers,
                          const client::ArchiveUploadRequest& request,
                          pro::proxy_view<ArchiveUploadTransport> transport)
        -> boost::cobalt::task<client::ArchiveUploadResult>;
} // namespace netdisk::service::transfer
