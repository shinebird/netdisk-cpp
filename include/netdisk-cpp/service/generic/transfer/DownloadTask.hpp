#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadSink.hpp"

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    struct DownloadRetryable : std::runtime_error
    {
            using runtime_error::runtime_error;
    };
    struct DownloadTransfer
    {
            const client::ClientOptions& options_;
            core::work::WorkManager& workers_;
            DownloadSink sink_;
            bool header_{};
            std::uint64_t range_start_{}, range_end_{};

            auto begin(std::uint64_t size, std::uint64_t first, std::uint64_t length,
                       const std::string& version) -> boost::cobalt::task<void>;
            auto write(std::uint64_t offset, std::string_view bytes) -> boost::cobalt::task<void>;
            void progress(const char* phase) const;
    };
    PRO_DEF_MEM_DISPATCH(PlanFileDownload, plan);
    PRO_DEF_MEM_DISPATCH(CallDownload, receive);
    struct DownloadTransport
        : pro::facade_builder::add_convention<PlanFileDownload,
                                              boost::cobalt::task<FileDeltaReply>(
                                                  DownloadTransfer&, const FileDeltaQuery&)>::
              add_convention<CallDownload, boost::cobalt::task<void>(DownloadTransfer&)>::build
    {
    };
    auto runDownload(pro::proxy_view<DownloadTransport> transport, DownloadTransfer& transfer)
        -> boost::cobalt::task<client::DownloadResult>;
} // namespace netdisk::service::transfer
