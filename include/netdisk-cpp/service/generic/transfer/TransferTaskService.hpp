#pragma once

#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/TransferTaskRepository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReceiptService.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskListObserver.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskManagement.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskNaming.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <expected>
#include <functional>
#include <map>
#include <set>
#include <utility>

#include <boost/asio/strand.hpp>

namespace netdisk::service::runtime
{
    class ServerMonitor;
}

namespace netdisk::service::transfer
{
    enum class TaskError : std::uint8_t
    {
        invalid,
        missing,
        duplicate,
        conflict,
        busy,
        draining,
        unavailable
    };
    using TaskResult = std::expected<TaskSnapshot, TaskError>;

    struct TaskReceiptLookups
    {
            utils::ssl::TrustStore trust_;
            ReceiptLookup https_{}, grpc_{};
    };

    class TransferTaskService
    {
        public:
            ArchiveReceiptService receipts_;
            PreflightBudget preflight_;
            PreflightRegistry sessions_;
            integrity::Registry integrity_;
            std::shared_ptr<runtime::ServerMonitor> monitor_;
            IncrementalRegistry incremental_;
            std::function<boost::cobalt::task<PreflightReport>(TaskRequest, std::stop_token,
                                                               PreflightSession&)>
                inspect_peer_;
            unsigned hello_bytes_{};
            bool allow_archive_links_{};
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
            auto prepareResume(std::int64_t, TaskRequest&) -> boost::cobalt::task<void>;
            auto start(std::int64_t owner, TaskRequest request) -> boost::cobalt::task<TaskResult>;
            auto list(std::int64_t owner) -> boost::cobalt::task<std::vector<TaskSnapshot>>;
            auto setRate(std::int64_t owner, TaskRateRequest request)
                -> boost::cobalt::task<TaskResult>;
            auto rename(std::int64_t owner, RenameTaskRequest request)
                -> boost::cobalt::task<TaskResult>;
            auto manage(std::int64_t owner, TaskManagementRequest request)
                -> boost::cobalt::task<std::expected<TaskManagementResults, TaskError>>;
            auto subscribe(std::int64_t owner) { return observer_.subscribe(owner); }
            auto status(std::int64_t owner, std::string id, bool stop = false)
                -> boost::cobalt::task<TaskResult>;
            auto verify(std::int64_t owner, TaskRequest request, std::stop_token stop)
                -> boost::cobalt::task<TaskResult>;
            void initialize(repository::TransferTaskStore store, TaskReceiptLookups lookups);
            auto persistent() const -> bool { return store_->capabilities().persistent_; }
            void cleanup();
            void beginDrain();

        private:
            using Row = repository::TransferTaskRecord;
            struct Record
            {
                    TaskSnapshot info_;
                    std::shared_ptr<TaskSession> session_;
            };
            using Key = std::pair<std::int64_t, std::string>;
            using Entries = std::map<Key, Record>;
            boost::asio::any_io_executor executor_;
            boost::asio::strand<boost::asio::any_io_executor> registry_;
            core::work::WorkManager& workers_;
            const unsigned upload_limit_, extraction_limit_;
            repository::TransferTaskStore store_;
            TaskReceiptLookups lookups_;
            std::set<Key> checking_;
            Prepare prepare_, grpc_upload_, pull_, grpc_pull_, verified_https_upload_;
            Entries entries_;
            bool storage_failed_{};
            std::atomic_bool draining_{};
            TaskListObserver observer_;
            auto readList(std::int64_t owner) -> TaskView;
            auto snapshot(const Row& row) -> TaskSnapshot;
            auto save(Row& row) -> boost::cobalt::task<void>;
            auto checkpoint(Row& row, const TaskSession& session, const ArchiveReceipt& expected)
                -> boost::cobalt::task<void>;
            static void sample(Record& record);
            static void cancel(Record& record);
            auto execute(Row row, std::shared_ptr<TaskSession> session, Operation op)
                -> boost::cobalt::task<void>;
    };
} // namespace netdisk::service::transfer
