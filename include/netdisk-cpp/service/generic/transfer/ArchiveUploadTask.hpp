#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceipt.hpp"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"

#include <memory>
#include <stop_token>

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    struct TaskSession;
    using ReceiptLookup = boost::cobalt::task<ArchiveStatus> (*)(const client::ClientOptions&,
                                                                 const std::string&,
                                                                 const std::string&);
    struct ArchiveCheck
    {
            client::ClientOptions peer_;
            ReceiptLookup lookup_{};
            std::string id_;
            std::optional<ArchiveReceipt> expected_;
            auto query(const std::string& token, std::stop_token stop, bool retry) const
                -> boost::cobalt::task<std::optional<ArchiveStatus>>;
    };
    void validateStatus(const ArchiveStatus& status, const std::string& id);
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
            auto expectedReceipt() const -> ArchiveReceipt;
            void progress(const std::string& phase) const;

        public:
            const client::ClientOptions& options_;
            const client::ArchiveUploadRequest& request_;
            ArchivePlan plan_;
            std::shared_ptr<ArchiveCheck> check_;
            bool recovered_{};
            void enableReceipts(ReceiptLookup lookup);
            void freeze();
            auto prepareCommit() -> boost::cobalt::task<void>;
            auto recover(const std::string& token, bool committing)
                -> boost::cobalt::task<std::optional<ArchiveReceipt>>;
            std::shared_ptr<TaskSession> task_;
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
    auto executeArchiveUpload(const client::ClientOptions& options,
                              const client::ArchiveUploadRequest& request,
                              const core::work::WorkPermit& permit,
                              pro::proxy_view<ArchiveUploadTransport> transport,
                              std::shared_ptr<TaskSession> task = {})
        -> boost::cobalt::task<client::ArchiveUploadResult>;
    auto runArchiveUpload(const client::ClientOptions& options, core::work::WorkManager& workers,
                          const client::ArchiveUploadRequest& request,
                          pro::proxy_view<ArchiveUploadTransport> transport)
        -> boost::cobalt::task<client::ArchiveUploadResult>;
} // namespace netdisk::service::transfer
