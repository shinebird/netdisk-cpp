#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveExtraction.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadSink.hpp"

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    class ArchiveTransfer
    {
            bool header_{};
            void progress() const;

        public:
            const client::ClientOptions& options_;
            core::work::WorkManager& workers_;
            const client::DownloadRequest& input_;
            const ArchiveRequest& request_;
            ArchiveReceiver* receiver_{};
            auto received() const -> std::uint64_t;
            auto stop() const -> std::stop_token;
            ArchivePlan plan_;
            std::string filename_;
            DownloadSink sink_;

            ArchiveTransfer(const client::ClientOptions& options, core::work::WorkManager& workers,
                            const client::DownloadRequest& request);
            void accept(std::string_view method, std::string_view codec, int level);
            auto write(std::uint64_t offset, std::string_view data) -> boost::cobalt::task<void>;
    };
    PRO_DEF_MEM_DISPATCH(CallArchive, receive);
    struct ArchiveTransport
        : pro::facade_builder::add_convention<CallArchive,
                                              boost::cobalt::task<void>(ArchiveTransfer&)>::build
    {
    };
    auto runExtraction(pro::proxy_view<ArchiveTransport> transport, ArchiveTransfer& transfer)
        -> boost::cobalt::task<client::ExtractionResult>;
    auto runArchive(pro::proxy_view<ArchiveTransport> transport, ArchiveTransfer& transfer)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::transfer
