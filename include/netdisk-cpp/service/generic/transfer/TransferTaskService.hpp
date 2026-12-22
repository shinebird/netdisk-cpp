#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <chrono>
#include <expected>
#include <functional>
#include <map>
#include <utility>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

namespace netdisk::service::transfer
{
    enum class TaskError : std::uint8_t
    {
        invalid,
        missing,
        duplicate,
        busy,
        draining
    };
    using TaskResult = std::expected<TaskSnapshot, TaskError>;

    class TransferTaskService
    {
        public:
            ArchiveReceiptService receipts_;
            using Operation = std::function<boost::cobalt::task<void>(std::shared_ptr<TaskSession>,
                                                                      core::work::WorkPermit&)>;
            using Prepare = std::function<Operation(TaskRequest)>;
            TransferTaskService(boost::asio::any_io_executor executor,
                                core::work::WorkManager& workers,
                                const core::work::WorkOptions& options, Prepare prepare,
                                Prepare grpc_upload = {}, Prepare pull = {}, Prepare grpc_pull = {},
                                Prepare verified_https_upload = {});
            auto supportsVerifiedHttpsUpload() const -> bool
            {
                return static_cast<bool>(verified_https_upload_);
            }
            auto supportsGrpcUpload() const -> bool { return static_cast<bool>(grpc_upload_); }
            auto supportsPull() const -> bool { return static_cast<bool>(pull_); }
            auto supportsGrpcPull() const -> bool { return static_cast<bool>(grpc_pull_); }
            auto start(std::int64_t owner, TaskRequest request) -> boost::cobalt::task<TaskResult>;
            auto list(std::int64_t owner) -> boost::cobalt::task<std::vector<TaskSnapshot>>;
            auto status(std::int64_t owner, std::string id, bool stop = false)
                -> boost::cobalt::task<TaskResult>;
            auto verify(std::int64_t owner, TaskRequest request, std::stop_token stop)
                -> boost::cobalt::task<TaskResult>;
            void beginDrain();

        private:
            using Clock = std::chrono::steady_clock;
            struct Record
            {
                    TaskSnapshot info_;
                    std::shared_ptr<ArchiveCheck> check_;
                    bool checking_{};
                    std::shared_ptr<TaskSession> session_;
                    Clock::time_point ended_{};
                    std::uint64_t sequence_{};
            };
            using Key = std::pair<std::int64_t, std::string>;
            using Entries = std::map<Key, Record>;
            boost::asio::any_io_executor executor_;
            boost::asio::strand<boost::asio::any_io_executor> registry_;
            core::work::WorkManager& workers_;
            const unsigned upload_limit_, extraction_limit_;
            boost::asio::steady_timer expiry_;
            bool scheduled_{};
            Prepare prepare_, grpc_upload_, pull_, grpc_pull_, verified_https_upload_;
            Entries entries_;
            std::uint64_t sequence_{};
            std::atomic_bool draining_{};
            void prune(std::int64_t owner);
            static void sample(Record& record);
            static void cancel(Record& record);
            auto execute(Key key, std::shared_ptr<TaskSession> session, TaskKind kind, Operation op)
                -> boost::cobalt::task<void>;
    };
} // namespace netdisk::service::transfer
