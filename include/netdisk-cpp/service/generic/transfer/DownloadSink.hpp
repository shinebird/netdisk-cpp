#pragma once

#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace netdisk::service::transfer
{
    struct FileChanged : std::runtime_error
    {
            FileChanged() : std::runtime_error("Remote file version changed") {}
    };

    // Calls are serialized on the bounded file pool. Only durable bytes are resumable.
    class DownloadSink
    {
            const client::ClientOptions& options_;
            const client::DownloadRequest& request_;
            repository::DownloadRecord record_;
            std::unique_ptr<DownloadJournal> journal_;
            std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, std::fclose};
            std::unique_ptr<std::FILE, decltype(&std::fclose)> basis_{nullptr, std::fclose};
            std::uint64_t copied_{};
            utils::Sha256 hash_;
            std::uint64_t written_{};
            void prepareTarget(const std::filesystem::path& name);
            void checkpoint(bool final);
            void publish();
            void state(const char* value);

        public:
            DownloadSink(const client::ClientOptions& options,
                         const client::DownloadRequest& request)
                : options_(options), request_(request)
            {
            }
            ~DownloadSink();
            void prepare();
            auto signatures() -> FileDeltaQuery;
            auto plan(const FileDeltaQuery&, const FileDeltaReply&) -> utils::delta::DeltaPlan;
            void copy(std::uint64_t basis, std::uint64_t length);
            void beginArchive(const std::string& filename);
            void appendArchive(std::uint64_t offset, std::string_view block);
            void discard();
            void begin(std::uint64_t size, const std::string& version);
            void append(std::uint64_t offset, std::string_view block, std::size_t max_chunk = 0);
            void finish();
            void pause(bool stale);
            auto received() const { return written_; }
            auto record() const -> const repository::DownloadRecord& { return record_; }
            static void abort(const std::filesystem::path& directory, const std::string& task);
    };
} // namespace netdisk::service::transfer
