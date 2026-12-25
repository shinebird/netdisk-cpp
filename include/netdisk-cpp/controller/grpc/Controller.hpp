#pragma once

#include "netdisk-cpp/controller/generic/security/Authentication.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <atomic>
#include <memory>
#include <semaphore>

#include <boost/asio/any_io_executor.hpp>

#include <grpcpp/server_builder.h>

namespace netdisk::service::files
{
    class SearchBudget;
}
namespace netdisk::service::session
{
    class SessionService;
}
namespace netdisk::service::transfer
{
    class UploadService;
    class BatchDownloadService;
    class TransferTaskService;
} // namespace netdisk::service::transfer
namespace netdisk::controller::grpc
{
    class TransferController final : public transfer::v1::Transfer::CallbackService
    {
        public:
            TransferController(boost::asio::any_io_executor executor,
                               security::Authentication& authentication,
                               netdisk::core::work::WorkManager& workers,
                               service::transfer::UploadService* resumable = nullptr,
                               service::transfer::BatchDownloadService* batches = nullptr,
                               service::session::SessionService* sessions = nullptr,
                               service::transfer::TransferTaskService* tasks = nullptr,
                               std::shared_ptr<service::files::SearchBudget> searches = {});
            void setReady(bool ready) noexcept { ready_ = ready; }

            auto GetServerStatus(::grpc::CallbackServerContext*,
                                 const transfer::v1::GetServerStatusRequest*,
                                 transfer::v1::GetServerStatusResponse*)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetCapabilities(::grpc::CallbackServerContext* context,
                                 const transfer::v1::GetCapabilitiesRequest* request,
                                 transfer::v1::GetCapabilitiesResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto
            StartDownloadAndExtract(::grpc::CallbackServerContext* context,
                                    const transfer::v1::StartDownloadAndExtractRequest* request,
                                    transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto StartBatchUpload(::grpc::CallbackServerContext* context,
                                  const transfer::v1::StartBatchUploadRequest* request,
                                  transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetArchiveUploadReceipt(::grpc::CallbackServerContext* context,
                                         const transfer::v1::ArchiveReceiptRequest* request,
                                         transfer::v1::ArchiveReceiptStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto VerifyTransferTask(::grpc::CallbackServerContext* context,
                                    const transfer::v1::VerifyTransferTaskRequest* request,
                                    transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto ListTransferTasks(::grpc::CallbackServerContext* context,
                                   const transfer::v1::ListTransferTasksRequest* request,
                                   transfer::v1::ListTransferTasksResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetTransferTask(::grpc::CallbackServerContext* context,
                                 const transfer::v1::TransferTaskReference* request,
                                 transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto StartLimitedBatchUpload(::grpc::CallbackServerContext* context,
                                         const transfer::v1::StartBatchUploadRequest* request,
                                         transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto StartLimitedDownloadAndExtract(
                ::grpc::CallbackServerContext* context,
                const transfer::v1::StartDownloadAndExtractRequest* request,
                transfer::v1::TransferTask* response) -> ::grpc::ServerUnaryReactor* override;
            auto SetTransferTaskRate(::grpc::CallbackServerContext* context,
                                     const transfer::v1::SetTransferTaskRateRequest* request,
                                     transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto RenameTransferTask(::grpc::CallbackServerContext* context,
                                    const transfer::v1::RenameTransferTaskRequest* request,
                                    transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto ManageTransferTasks(::grpc::CallbackServerContext* context,
                                     const transfer::v1::ManageTransferTasksRequest* request,
                                     transfer::v1::ManageTransferTasksResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto StopTransferTask(::grpc::CallbackServerContext* context,
                                  const transfer::v1::TransferTaskReference* request,
                                  transfer::v1::TransferTask* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto Logout(::grpc::CallbackServerContext* context,
                        const transfer::v1::LogoutRequest* request,
                        transfer::v1::LogoutResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto OpenIncrementalPreflight(::grpc::CallbackServerContext*,
                                          const transfer::v1::ArchiveIncrementalFrame*,
                                          transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto FinishIncrementalPreflight(::grpc::CallbackServerContext*,
                                            const transfer::v1::ArchiveIncrementalFrame*,
                                            transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto OpenArchiveResume(::grpc::CallbackServerContext*,
                                   const transfer::v1::ArchiveIncrementalFrame*,
                                   transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto PrepareArchiveResume(::grpc::CallbackServerContext*,
                                      const transfer::v1::ArchiveIncrementalFrame*,
                                      transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetArchiveResume(::grpc::CallbackServerContext*,
                                  const transfer::v1::ArchiveIncrementalFrame*,
                                  transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto ListArchiveCheckpoints(::grpc::CallbackServerContext*,
                                        const transfer::v1::ArchiveIncrementalFrame*,
                                        transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto PauseArchiveResume(::grpc::CallbackServerContext*,
                                    const transfer::v1::ArchiveIncrementalFrame*,
                                    transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto AbortArchiveResume(::grpc::CallbackServerContext*,
                                    const transfer::v1::ArchiveIncrementalFrame*,
                                    transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto PreflightArchiveResume(::grpc::CallbackServerContext*,
                                        const transfer::v1::ArchiveIncrementalFrame*,
                                        transfer::v1::ArchiveIncrementalFrame*)
                -> ::grpc::ServerUnaryReactor* override;
            auto OpenArchiveIncremental(::grpc::CallbackServerContext* context,
                                        const transfer::v1::ArchiveIncrementalFrame* request,
                                        transfer::v1::ArchiveIncrementalFrame* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto AdvanceArchiveIncremental(::grpc::CallbackServerContext* context,
                                           const transfer::v1::ArchiveIncrementalFrame* request,
                                           transfer::v1::ArchiveIncrementalFrame* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto SealArchiveIncremental(::grpc::CallbackServerContext* context,
                                        const transfer::v1::ArchiveIncrementalFrame* request,
                                        transfer::v1::ArchiveIncrementalFrame* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetArchiveIncrementalStatus(::grpc::CallbackServerContext* context,
                                             const transfer::v1::ArchiveIncrementalFrame* request,
                                             transfer::v1::ArchiveIncrementalFrame* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto CancelArchiveIncremental(::grpc::CallbackServerContext* context,
                                          const transfer::v1::ArchiveIncrementalFrame* request,
                                          transfer::v1::ArchiveIncrementalFrame* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto OpenIntegrityVerification(::grpc::CallbackServerContext*,
                                           const transfer::v1::OpenIntegrityRequest*,
                                           transfer::v1::IntegrityProgress*)
                -> ::grpc::ServerUnaryReactor* override;
            auto RunIntegrityVerification(::grpc::CallbackServerContext*,
                                          const transfer::v1::IntegrityRequest*,
                                          transfer::v1::IntegrityReport*)
                -> ::grpc::ServerUnaryReactor* override;
            auto ScanIntegrityEntries(::grpc::CallbackServerContext*,
                                      const transfer::v1::IntegrityScan*)
                -> ::grpc::ServerWriteReactor<transfer::v1::IntegrityBatch>* override;
            auto GetIntegrityDigests(::grpc::CallbackServerContext*,
                                     const transfer::v1::IntegritySelection*)
                -> ::grpc::ServerWriteReactor<transfer::v1::IntegrityBatch>* override;
            auto GetIntegrityStatus(::grpc::CallbackServerContext*,
                                    const transfer::v1::IntegrityReference*,
                                    transfer::v1::IntegrityProgress*)
                -> ::grpc::ServerUnaryReactor* override;
            auto CancelIntegrityVerification(::grpc::CallbackServerContext*,
                                             const transfer::v1::IntegrityReference*,
                                             transfer::v1::IntegrityProgress*)
                -> ::grpc::ServerUnaryReactor* override;
            auto OpenArchivePreflight(::grpc::CallbackServerContext* context,
                                      const transfer::v1::OpenArchivePreflightRequest* request,
                                      transfer::v1::ArchivePreflightStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetArchivePreflightStatus(::grpc::CallbackServerContext* context,
                                           const transfer::v1::ArchivePreflightReference* request,
                                           transfer::v1::ArchivePreflightStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto CancelArchivePreflight(::grpc::CallbackServerContext* context,
                                        const transfer::v1::ArchivePreflightReference* request,
                                        transfer::v1::ArchivePreflightStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto
            PreflightDownloadAndExtract(::grpc::CallbackServerContext* context,
                                        const transfer::v1::StartDownloadAndExtractRequest* request,
                                        transfer::v1::ArchivePreflightReport* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto PreflightBatchUpload(::grpc::CallbackServerContext* context,
                                      const transfer::v1::StartBatchUploadRequest* request,
                                      transfer::v1::ArchivePreflightReport* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto SelectArchivePreflightEntries(
                ::grpc::CallbackServerContext* context,
                const transfer::v1::SelectArchivePreflightEntriesRequest* request,
                transfer::v1::ArchivePreflightStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto PreflightArchiveSource(::grpc::CallbackServerContext* context,
                                        const transfer::v1::PreflightArchiveSourceRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::ArchivePreflightEvent>* override;
            auto PreflightArchiveDestination(
                ::grpc::CallbackServerContext* context,
                const transfer::v1::PreflightArchiveDestinationRequest* request,
                transfer::v1::ArchivePreflightReport* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto SearchFiles(::grpc::CallbackServerContext* context,
                             const transfer::v1::SearchFilesRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::SearchFilesResponse>* override;
            auto ListFiles(::grpc::CallbackServerContext* context,
                           const transfer::v1::ListFilesRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::ListFilesResponse>* override;
            auto GetFileInfo(::grpc::CallbackServerContext* context,
                             const transfer::v1::GetFileInfoRequest* request,
                             transfer::v1::GetFileInfoResponse* response)
                -> ::grpc::ServerUnaryReactor* override;

            auto DownloadFile(::grpc::CallbackServerContext* context,
                              const transfer::v1::DownloadFileRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::DownloadFileResponse>* override;

            auto DownloadArchive(::grpc::CallbackServerContext* context,
                                 const transfer::v1::DownloadArchiveRequest* request)
                -> ::grpc::ServerWriteReactor<transfer::v1::DownloadArchiveResponse>* override;

            auto UploadFile(::grpc::CallbackServerContext* context,
                            transfer::v1::UploadFileResponse* response)
                -> ::grpc::ServerReadReactor<transfer::v1::UploadFileRequest>* override;

            auto UploadArchive(::grpc::CallbackServerContext* context,
                               transfer::v1::UploadArchiveResponse* response)
                -> ::grpc::ServerReadReactor<transfer::v1::UploadArchiveRequest>* override;

            auto
            CreateBatchDownloadLinks(::grpc::CallbackServerContext* context,
                                     const transfer::v1::CreateBatchDownloadLinksRequest* request,
                                     transfer::v1::CreateBatchDownloadLinksResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto ListBatchDownloadLinks(::grpc::CallbackServerContext* context,
                                        const transfer::v1::ListBatchDownloadLinksRequest* request,
                                        transfer::v1::ListBatchDownloadLinksResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto
            RevokeBatchDownloadLinks(::grpc::CallbackServerContext* context,
                                     const transfer::v1::RevokeBatchDownloadLinksRequest* request,
                                     transfer::v1::RevokeBatchDownloadLinksResponse* response)
                -> ::grpc::ServerUnaryReactor* override;

            auto PreflightDeltaUpload(::grpc::CallbackServerContext*,
                                      const transfer::v1::PreflightDeltaUploadRequest*,
                                      transfer::v1::PreflightFileReply*)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetPreflightUploadSignatures(::grpc::CallbackServerContext*,
                                              const transfer::v1::PreflightUploadSignaturesRequest*,
                                              transfer::v1::PreflightFileReply*)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetUploadSignatures(::grpc::CallbackServerContext*,
                                     const transfer::v1::FileSignatureRequest*,
                                     transfer::v1::FileSignatures*)
                -> ::grpc::ServerUnaryReactor* override;
            auto WriteUploadDelta(::grpc::CallbackServerContext*, transfer::v1::UploadStatus*)
                -> ::grpc::ServerReadReactor<transfer::v1::WriteUploadDeltaRequest>* override;
            auto PlanDeltaDownload(::grpc::CallbackServerContext*,
                                   const transfer::v1::FilePlanRequest*,
                                   transfer::v1::FilePlanReply*)
                -> ::grpc::ServerUnaryReactor* override;
            auto BeginUpload(::grpc::CallbackServerContext* context,
                             const transfer::v1::BeginUploadRequest* request,
                             transfer::v1::UploadStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto GetUploadStatus(::grpc::CallbackServerContext* context,
                                 const transfer::v1::UploadReference* request,
                                 transfer::v1::UploadStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto ListUploads(::grpc::CallbackServerContext* context,
                             const transfer::v1::ListUploadsRequest* request,
                             transfer::v1::ListUploadsResponse* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto AbortUpload(::grpc::CallbackServerContext* context,
                             const transfer::v1::UploadReference* request,
                             transfer::v1::UploadStatus* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto CommitUpload(::grpc::CallbackServerContext* context,
                              const transfer::v1::CommitUploadRequest* request,
                              transfer::v1::UploadReceipt* response)
                -> ::grpc::ServerUnaryReactor* override;
            auto WriteUpload(::grpc::CallbackServerContext* context,
                             transfer::v1::UploadStatus* response)
                -> ::grpc::ServerReadReactor<transfer::v1::WriteUploadRequest>* override;
            auto StreamUpload(::grpc::CallbackServerContext* context)
                -> ::grpc::ServerBidiReactor<transfer::v1::WriteUploadRequest,
                                             transfer::v1::UploadStatus>* override;

        private:
            boost::asio::any_io_executor executor_;
            security::Authentication& authentication_;
            auto incrementalCall(::grpc::CallbackServerContext* context,
                                 const transfer::v1::ArchiveIncrementalFrame* request,
                                 transfer::v1::ArchiveIncrementalFrame* response,
                                 std::string_view action) -> ::grpc::ServerUnaryReactor*;
            core::work::WorkManager& workers_;
            std::counting_semaphore<32> listings_{32};
            std::counting_semaphore<32> downloads_{32};
            std::counting_semaphore<32> uploads_{32};
            service::transfer::UploadService* resumable_;
            service::transfer::BatchDownloadService* batches_;
            service::session::SessionService* sessions_;
            service::transfer::TransferTaskService* tasks_;
            std::shared_ptr<service::files::SearchBudget> searches_;
            std::atomic_bool ready_{};
    };

    // The controller must outlive the server. Keep its executor running through shutdown.
    void registerAll(::grpc::ServerBuilder& builder, TransferController& controller);
} // namespace netdisk::controller::grpc
