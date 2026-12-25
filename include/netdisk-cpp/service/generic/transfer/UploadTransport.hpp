#pragma once
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/delta/DeltaCursor.hpp"

#include <stdexcept>

#include <proxy/proxy.h>

namespace netdisk::service::transfer
{
    enum class Operation
    {
        capabilities,
        begin,
        status,
        signatures,
        write,
        commit,
        abort,
        ordinary
    };
    struct Reply
    {
            std::string state_, id_, directory_, name_, prefix_, digest_;
            std::uint64_t size_{}, offset_{}, verified_{};
            std::int64_t committed_{};
            unsigned checkpoint_{}, chunk_{}, stream_chunk_{};
            bool ordinary_{}, cross_{}, prefix_digest_{}, stream_upload_{};
            bool supports_delta_{};
            repository::FileDeltaRecord delta_;
            std::string signatures_;
    };
    struct Retryable : std::runtime_error
    {
            using runtime_error::runtime_error;
    };
    struct Transfer
    {
            const client::ClientOptions& options_;
            core::work::WorkManager& workers_;
            LocalUpload task_;
            std::unique_ptr<UploadSource> source_;
            unsigned chunk_{}, stream_chunk_{};
            unsigned first_block_{};
            bool prefix_digest_{}, stream_upload_{};
            repository::FileDeltaRecord progress_delta_;
            std::optional<utils::delta::DeltaPlan> plan_;
            std::vector<utils::delta::DeltaSlice> slices_;
            std::unique_ptr<utils::delta::DeltaCursor> cursor_;
            void progress(const std::string& phase, std::uint64_t sent,
                          std::uint64_t confirmed) const;
            auto read(std::size_t size) -> boost::cobalt::task<std::string_view>;
            void check() const;
    };
    PRO_DEF_MEM_DISPATCH(CallUpload, exchange);
    struct UploadTransport
        : pro::facade_builder::add_convention<CallUpload, boost::cobalt::task<Reply>(
                                                              Operation, Transfer&)>::build
    {
    };
    using Transport = pro::proxy_view<UploadTransport>;
} // namespace netdisk::service::transfer
