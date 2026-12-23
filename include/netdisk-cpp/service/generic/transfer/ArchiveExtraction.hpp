#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::client
{
    struct ClientOptions;
    struct DownloadRequest;
    struct ExtractionResult;
} // namespace netdisk::client

namespace netdisk::service::transfer
{
    struct TaskSession;
    struct PartialPublication : std::runtime_error
    {
            explicit PartialPublication(std::uint64_t count)
                : std::runtime_error("Partial archive publication: " + std::to_string(count)),
                  published_(count)
            {
            }
            std::uint64_t published_;
    };
    class ArchiveBuffer;
    class IncrementalPlan;
    class ArchiveReceiver
    {
            ArchiveBuffer& input_;
            std::stop_token stop_;
            std::uint64_t received_{};

        public:
            ArchiveReceiver(ArchiveBuffer& input, std::stop_token stop) : input_(input), stop_(stop)
            {
            }
            auto stop() const -> std::stop_token { return stop_; }
            auto received() const -> std::uint64_t { return received_; }
            auto append(std::uint64_t offset, std::span<const char> data)
                -> boost::cobalt::task<bool>;
    };

    PRO_DEF_MEM_DISPATCH(ReadArchiveBody, receive);
    // Only a normal return commits. Uploads must supply a digest, downloads may omit it.
    struct ArchiveBodySource
        : pro::facade_builder::add_convention<ReadArchiveBody, boost::cobalt::task<std::string>(
                                                                   ArchiveReceiver&)>::build
    {
    };

    namespace detail
    {
        struct ExtractionTarget
        {
                std::filesystem::path root_;
                std::string_view method_;
                utils::compression::ArchiveConflictPolicy conflict_{};
                const client::ClientOptions* client_{};
                std::string format_, filter_;
                TaskSession* task_{};
                ArchiveReceiptService::Claim* claim_{};
                utils::compression::ArchiveLinks links_{};
                std::shared_ptr<IncrementalPlan> plan_;
        };
        auto receiveStaged(const core::work::WorkPermit& permit, ExtractionTarget& target,
                           pro::proxy_view<ArchiveBodySource> source, std::stop_token stop)
            -> boost::cobalt::task<ArchiveReceipt>;
        auto receiveStaged(core::work::WorkManager& workers, ExtractionTarget& target,
                           pro::proxy_view<ArchiveBodySource> source, std::stop_token stop)
            -> boost::cobalt::task<ArchiveReceipt>;
    } // namespace detail

    struct ArchiveDownloadSource
        : pro::facade_builder::add_convention<ReadArchiveBody,
                                              boost::cobalt::task<void>(ArchiveReceiver&)>::build
    {
    };
    auto extractDownload(const client::ClientOptions& options, core::work::WorkManager& workers,
                         const client::DownloadRequest& request, std::string_view method,
                         pro::proxy_view<ArchiveDownloadSource> source)
        -> boost::cobalt::task<client::ExtractionResult>;
} // namespace netdisk::service::transfer
