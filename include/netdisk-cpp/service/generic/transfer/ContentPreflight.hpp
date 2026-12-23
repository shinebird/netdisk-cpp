#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"

namespace netdisk::service::transfer
{
    void checkBatch(const Manifest&, const PreflightReport&, bool probe);
    auto hashCandidates(core::work::WorkManager&, const Manifest&, const Indexes&,
                        PreflightSession&, std::stop_token) -> boost::cobalt::task<Digests>;
    auto compareContent(core::work::WorkManager&, ContentProbe&, const Digests&, PreflightSession&,
                        std::stop_token) -> boost::cobalt::task<void>;
    auto destinationBatch(core::work::WorkManager&, PreflightRun&, const DestinationCheck&,
                          const Manifest&, bool, const Digests&)
        -> boost::cobalt::task<PreflightReport>;
    struct ContentStream
    {
            bool content_;
            Manifest pending_;
            std::string token_;
            auto next(core::work::WorkManager&, PreflightScan&, PreflightRun&)
                -> boost::cobalt::task<PreflightBatch>;
    };
} // namespace netdisk::service::transfer
