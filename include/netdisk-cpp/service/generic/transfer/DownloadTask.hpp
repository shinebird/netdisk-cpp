#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadSink.hpp"

#include <memory>
#include <optional>

#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/promise.hpp>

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
    // Bounded ring buffer (up to 4 MiB) that overlaps network reads with batched
    // file writes, SHA-256 hashing, and checkpoint fsync/SQLite commits on the file worker pool.
    class DownloadPipe
    {
            struct State;
            DownloadTransfer& transfer_;
            std::shared_ptr<State> state_;
            std::optional<boost::cobalt::promise<void>> active_;
            auto drain(boost::asio::executor_arg_t, boost::cobalt::executor)
                -> boost::cobalt::promise<void>;

        public:
            explicit DownloadPipe(DownloadTransfer& transfer, std::size_t max_chunk = 0);
            ~DownloadPipe();
            DownloadPipe(const DownloadPipe&) = delete;
            auto operator=(const DownloadPipe&) -> DownloadPipe& = delete;

            auto takeBuffer(std::size_t capacity) -> std::string;
            auto push(std::uint64_t offset, std::string bytes) -> boost::cobalt::task<void>;
            auto flush() -> boost::cobalt::task<void>;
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
