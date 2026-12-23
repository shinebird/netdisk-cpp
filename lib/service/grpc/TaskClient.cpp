#include "netdisk-cpp/service/grpc/TaskClient.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ArchiveConflict.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <memory>

#include <agrpc/client_callback.hpp>
#include <agrpc/reactor_ptr.hpp>

#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace tx = service::transfer;
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        using Stub = pb::Transfer::Stub;
        using tx::TaskAction;
        using tx::TaskRefused;

        void checkStatus(const ::grpc::Status& status)
        {
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case OK:
                return;
            case ABORTED:
                throw TaskRefused("Task instance or name has changed. Refresh before editing.");
            case INVALID_ARGUMENT:
                throw TaskRefused("Invalid task request");
            case UNAUTHENTICATED:
                throw TaskRefused("Login expired");
            case PERMISSION_DENIED:
                throw TaskRefused("Permission denied");
            case NOT_FOUND:
                throw TaskRefused("Task not found");
            case UNIMPLEMENTED:
                throw TaskRefused("Task service not supported");
            case RESOURCE_EXHAUSTED:
                throw TaskRefused("Task queue full or limit exceeded");
            case UNAVAILABLE:
                throw tx::TaskUnavailable("Task server unavailable");
            default:
                throw std::runtime_error("Task request failed with gRPC status " +
                                         std::to_string(status.error_code()));
            }
        }

        auto decode(const pb::TransferTask& item) -> tx::TaskSnapshot
        {
            if (!item.has_progress() || item.task_id().size() != 16)
                throw std::runtime_error("Invalid task snapshot");
            tx::TaskSnapshot out;
            out.receipt_id_ = item.receipt_id();
            out.recovered_ = item.receipt_recovered();
            out.restored_ = item.restored();
            out.progress_incomplete_ = item.progress_incomplete();
            if (item.has_can_verify())
                out.can_verify_ = item.can_verify();
            out.id_ = tx::hex(item.task_id());
            out.instance_id_ = tx::hex(item.instance_id());
            out.hidden_ = item.hidden();
            out.display_name_ = item.display_name();
            out.name_version_ = item.name_version();
            out.limit_ = item.limit_bytes_per_second();
            out.effective_limit_ = item.effective_limit_bytes_per_second();
            out.rate_limited_ = item.rate_limited();
            out.throttle_wait_ms_ = item.throttle_wait_ms();
            out.limit_version_ = item.limit_version();
            out.proxy_type_ = item.proxy_type();
            out.delta_phase_ = item.delta_phase();
            out.resume_id_ = item.resume_id();
            out.previous_task_ = item.previous_task();
            out.can_resume_ = item.can_resume();
            out.retained_files_ = item.retained_files();
            out.retained_bytes_ = item.retained_bytes();
            if (item.has_tls_hello_record_bytes())
                out.hello_bytes_ = item.tls_hello_record_bytes();
            if (item.kind() == pb::BATCH_UPLOAD)
                out.kind_ = tx::TaskKind::batch_upload;
            else if (item.kind() != pb::DOWNLOAD_AND_EXTRACT)
                throw std::runtime_error("Unknown task kind");
            using enum tx::TaskState;
            switch (item.state())
            {
            case pb::QUEUED:
                out.state_ = queued;
                break;
            case pb::RUNNING:
                out.state_ = running;
                break;
            case pb::STOPPING:
                out.state_ = stopping;
                break;
            case pb::SUCCEEDED:
                out.state_ = succeeded;
                break;
            case pb::FAILED:
                out.state_ = failed;
                break;
            case pb::STOPPED:
                out.state_ = stopped;
                break;
            case pb::UNCERTAIN:
                out.state_ = uncertain;
                break;
            default:
                throw std::runtime_error("Unknown task state");
            }
            if (item.peer_protocol() == pb::PEER_GRPC && item.has_confirmed())
            {
                out.peer_protocol_ = tx::PeerProtocol::grpc;
                out.conflict_ =
                    utils::compression::archiveConflict(item.confirmed(), item.skip_existing());
            }
            else if (item.peer_protocol() == pb::PEER_HTTPS)
                out.peer_protocol_ = tx::PeerProtocol::https;
            else if (item.peer_protocol() != pb::PEER_PROTOCOL_UNSPECIFIED)
                throw std::runtime_error("Invalid peer protocol");
            const auto& pull = item.archive_pull();
            if (item.has_archive_pull())
            {
                if (item.has_archive_receipt() || item.has_published_files() ||
                    item.has_confirmed() || out.peer_protocol_ ||
                    (pull.protocol() != pb::PEER_HTTPS && pull.protocol() != pb::PEER_GRPC))
                    throw std::runtime_error("Invalid archive pull response");
                out.pull_protocol_ = pull.protocol() == pb::PEER_GRPC ? tx::PeerProtocol::grpc
                                                                      : tx::PeerProtocol::https;
                out.conflict_ =
                    utils::compression::archiveConflict(pull.confirmed(), item.skip_existing());
                out.digest_verified_ = pull.digest_verified();
                if (pull.has_published_files())
                    out.published_ = pull.published_files();
            }
            const auto& verified = item.verified_https_upload();
            if (item.has_verified_https_upload())
            {
                if (out.peer_protocol_ != tx::PeerProtocol::https || item.has_archive_receipt() ||
                    item.has_published_files() || item.has_confirmed())
                    throw std::runtime_error("Invalid verified HTTPS upload");
                out.verified_https_ = true;
                out.conflict_ =
                    utils::compression::archiveConflict(verified.confirmed(), item.skip_existing());
                if (verified.has_published_files())
                    out.published_ = verified.published_files();
            }
            if (item.has_archive_receipt() || pull.has_receipt() || verified.has_receipt())
            {
                const auto& r = item.has_archive_pull() ? pull.receipt()
                                : out.verified_https_   ? verified.receipt()
                                                        : item.archive_receipt();
                out.receipt_ = tx::ArchiveReceipt{
                    r.archive_size(),
                    r.extracted_size(),
                    r.file_count(),
                    r.directory_count(),
                    r.sha256(),
                    linkwire::stats(r),
                    skipwire::stats(r),
                    false,
                    {},
                    r.has_incremental() ? std::optional(decodeIncremental(r.incremental()))
                                        : std::nullopt};
            }
            if (item.skip_existing() &&
                out.conflict_ != utils::compression::ArchiveConflictPolicy::skip)
                throw std::runtime_error("Unexpected skip policy");
            if (!item.conflict_policy().empty())
            {
                if (!item.skip_existing())
                    throw std::runtime_error("Missing skip mode");
                out.conflict_ = utils::compression::comparisonPolicy(item.conflict_policy());
            }
            if (item.has_compared_bytes())
                out.compared_ = item.compared_bytes();
            if (item.has_skipping())
                out.skipping_ = utils::compression::ArchiveSkipStats{item.skipping().files(),
                                                                     item.skipping().bytes()};
            if (item.has_published_files())
                out.published_ = item.published_files();
            out.created_ = item.created_at_ms();
            out.started_ = item.started_at_ms();
            out.finished_ = item.finished_at_ms();
            out.error_ = item.error_code();
            const auto& progress = item.progress();
            out.file_ = progress.current_file();
            out.written_ = progress.current_file_bytes();
            out.files_ = progress.processed_files();
            out.transferred_ = progress.transferred_bytes();
            out.processed_ = progress.processed_bytes();
            if (progress.has_current_file_size())
                out.size_ = progress.current_file_size();
            if (progress.has_total_files())
                out.count_ = progress.total_files();
            if (progress.has_received_files())
                out.received_ = progress.received_files();
            return out;
        }

        void setProxy(const tx::TaskRequest& in, pb::TransferProxy& out)
        {
            out.set_type(in.proxy_type_);
            out.set_host(in.proxy_host_);
            out.set_port(in.proxy_port_);
            out.set_username(in.proxy_username_);
            out.set_password(in.proxy_password_);
        }

        class Channel
        {
                std::unique_ptr<Stub> stub_;
                const std::string& token_;
                std::stop_token stop_;

                template <class In, class Out>
                auto unary(void (Stub::async::*method)(::grpc::ClientContext*, const In*, Out*,
                                                       ::grpc::ClientUnaryReactor*),
                           const In& in, Out& out, std::string_view id = {}) -> cobalt::task<void>
                {
                    if (stop_.stop_requested())
                        throw TaskRefused("Task command cancelled");
                    if (in.ByteSizeLong() > 1024U * 1024U)
                        throw TaskRefused("Task request too large");
                    auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    if (!id.empty())
                        op->context().AddMetadata("netdisk-preflight-id", std::string(id));
                    if constexpr (!std::is_same_v<Out, pb::ArchivePreflightReport>)
                        op->context().set_deadline(std::chrono::system_clock::now() +
                                                   std::chrono::seconds(60));
                    op->start(method, stub_->async(), in, out);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    checkStatus(co_await op->wait_for_finish(cobalt::use_op));
                }

            public:
                Channel(const client::ClientOptions& options, const std::string& token)
                    : token_(token), stop_(options.stop_)
                {
                    stub_ = pb::Transfer::NewStub(createChannel(options));
                }

                auto features() -> cobalt::task<tx::TaskCapabilities>
                {
                    pb::GetCapabilitiesRequest req;
                    pb::GetCapabilitiesResponse res;
                    co_await unary(&Stub::async::GetCapabilities, req, res);
                    if (res.version() != 1 || !res.transfer_tasks())
                        throw TaskRefused("Server does not support background tasks");
                    tx::TaskCapabilities caps;
                    caps.skip_identical_ = res.archive_conflicts().version() == 1 &&
                                           res.archive_conflicts().skip_identical();
                    caps.overwrite_if_different_ = res.archive_conflicts().version() == 1 &&
                                                   res.archive_conflicts().overwrite_if_different();
                    caps.skip_push_ = res.archive_conflicts().version() == 1 &&
                                      res.archive_conflicts().background_push();
                    caps.skip_pull_ = res.archive_conflicts().version() == 1 &&
                                      res.archive_conflicts().background_pull();
                    caps.linked_push_ = linkwire::supports(res.background_archive_links(), false);
                    caps.linked_pull_ = linkwire::supports(res.background_archive_links(), true);
                    const auto& tree = res.background_archive_tree();
                    caps.archive_tree_ = tree.version() == tx::archive_tree_version &&
                                         tree.max_selections() >= tx::archive_tree_selections &&
                                         tree.max_request_bytes() >= tx::archive_request_bytes;
                    caps.rate_limit_ = res.task_rate_limit();
                    const auto& naming = res.task_naming();
                    caps.naming_ = naming.version() == 1 && naming.rename() &&
                                   naming.max_bytes() == tx::task_name_bytes &&
                                   naming.max_code_points() == tx::task_name_points;
                    const auto& management = res.task_management();
                    if (management.version() == 1 && management.batch_stop() &&
                        management.history_visibility())
                        caps.management_limit_ = management.max_items();
                    caps.upload_ = res.background_batch_upload();
                    caps.outbound_ = res.outbound_version() >= 1;
                    caps.verified_https_upload_ = res.background_verified_https_upload();
                    caps.grpc_upload_ = res.background_grpc_upload();
                    caps.extract_ = res.background_extraction();
                    caps.pull_ = res.background_archive_pull();
                    caps.grpc_pull_ = res.background_grpc_pull();
                    for (const auto& p : res.download())
                        caps.profiles_.push_back(
                            {p.method(), p.codec(), p.min_level(), p.max_level()});
                    co_return caps;
                }

                auto setRate(const tx::TaskRateRequest& in) -> cobalt::task<tx::TaskSnapshot>
                {
                    pb::SetTransferTaskRateRequest req;
                    req.mutable_task()->set_task_id(tx::binary(in.task_.id_, 16));
                    req.mutable_task()->set_instance_id(tx::binary(in.task_.instance_id_, 16));
                    req.set_limit_bytes_per_second(in.rate_);
                    req.set_limit_version(in.expected_version_);
                    pb::TransferTask res;
                    co_await unary(&Stub::async::SetTransferTaskRate, req, res);
                    co_return decode(res);
                }
                auto rename(const tx::RenameTaskRequest& in) -> cobalt::task<tx::TaskSnapshot>
                {
                    pb::RenameTransferTaskRequest req;
                    req.mutable_task()->set_task_id(tx::binary(in.task_.id_, 16));
                    req.mutable_task()->set_instance_id(tx::binary(in.task_.instance_id_, 16));
                    req.set_display_name(in.display_name_);
                    req.set_expected_name_version(in.expected_version_);
                    pb::TransferTask res;
                    co_await unary(&Stub::async::RenameTransferTask, req, res);
                    co_return decode(res);
                }

                auto manage(const tx::TaskManagementRequest& in)
                    -> cobalt::task<tx::TaskManagementResults>
                {
                    pb::ManageTransferTasksRequest req;
                    pb::ManageTransferTasksResponse res;
                    req.set_action(static_cast<pb::TaskManagementAction>(in.action_));
                    for (const auto& ref : in.tasks_)
                    {
                        auto* target = req.add_tasks();
                        target->set_task_id(tx::binary(ref.id_, 16));
                        target->set_instance_id(tx::binary(ref.instance_id_, 16));
                    }
                    co_await unary(&Stub::async::ManageTransferTasks, req, res);
                    tx::TaskManagementResults results;
                    for (const auto& item : res.results())
                    {
                        if (!pb::ManagedTaskResult::Result_IsValid(item.result()))
                            throw std::runtime_error("Invalid management result");
                        results.push_back({
                            {tx::hex(item.task().task_id()), tx::hex(item.task().instance_id())},
                            static_cast<tx::TaskManagementResult>(item.result())
                        });
                    }
                    co_return results;
                }

                static auto uploadRequest(const tx::TaskRequest& in, const std::string& id)
                    -> pb::StartBatchUploadRequest
                {
                    pb::StartBatchUploadRequest req;
                    req.set_java_compatible(in.java_compatible_);
                    req.set_task_id(id);
                    if (in.verified_https_port_)
                    {
                        auto* target = req.mutable_verified_https_target();
                        target->set_host(in.host_);
                        target->set_port(*in.verified_https_port_);
                        target->set_confirmed(in.conflict_ ==
                                              utils::compression::ArchiveConflictPolicy::overwrite);
                    }
                    else if (in.peer_protocol_ == tx::PeerProtocol::grpc)
                    {
                        auto* target = req.mutable_grpc_target();
                        target->set_host(in.host_);
                        target->set_port(in.peer_grpc_port_);
                        target->set_confirmed(in.conflict_ ==
                                              utils::compression::ArchiveConflictPolicy::overwrite);
                    }
                    else
                        req.set_host(in.host_);
                    req.set_username(in.username_);
                    req.set_token(in.token_);
                    linkwire::writeSelection(in, req);
                    if (in.resume_)
                    {
                        auto* d = req.mutable_recovery();
                        d->set_directory(in.destination_);
                        d->set_delta(in.delta_);
                        d->set_policy(std::string(comparisonName(in.conflict_)));
                        d->set_previous_task(in.previous_task_);
                    }
                    else if (in.incremental_)
                    {
                        auto* d = in.delta_ ? req.mutable_delta() : req.mutable_incremental();
                        d->set_directory(in.destination_);
                        d->set_policy(std::string(comparisonName(in.conflict_)));
                    }
                    else
                        skipwire::setDestination(req, in.conflict_, in.destination_);
                    req.set_display_name(in.display_name_);
                    req.set_method(in.method_);
                    req.set_codec(in.codec_);
                    req.set_level(in.level_);
                    if (in.hello_bytes_ ||
                        (!in.proxy_type_.empty() &&
                         (in.pull_port_ || in.peer_grpc_port_ || in.verified_https_port_)))
                    {
                        auto* route = req.mutable_outbound();
                        auto* address = req.has_grpc_target()
                                            ? req.mutable_grpc_target()->mutable_host()
                                        : req.has_verified_https_target()
                                            ? req.mutable_verified_https_target()->mutable_host()
                                            : req.mutable_host();
                        route->mutable_address()->swap(*address);
                        if (!in.proxy_type_.empty())
                            setProxy(in, *route->mutable_proxy());
                        if (in.hello_bytes_)
                            route->set_tls_hello_record_bytes(*in.hello_bytes_);
                    }
                    else if (!in.proxy_type_.empty())
                        setProxy(in, *req.mutable_proxy());
                    return req;
                }
                static auto extractionRequest(const tx::TaskRequest& in, const std::string& id)
                    -> pb::StartDownloadAndExtractRequest
                {
                    pb::StartDownloadAndExtractRequest req;
                    req.set_task_id(id);
                    if (in.pull_port_)
                    {
                        auto* peer = req.mutable_peer_archive();
                        peer->set_protocol(in.peer_protocol_ == tx::PeerProtocol::grpc
                                               ? pb::PEER_GRPC
                                               : pb::PEER_HTTPS);
                        peer->set_host(in.host_);
                        peer->set_port(*in.pull_port_);
                        peer->set_username(in.username_);
                        peer->set_token(in.token_);
                        linkwire::writeSelection(in, *peer);
                        peer->set_method(in.method_);
                        peer->set_codec(in.codec_);
                        peer->set_level(in.level_);
                        peer->set_confirmed(in.conflict_ ==
                                            utils::compression::ArchiveConflictPolicy::overwrite);
                        if (!in.expected_.empty())
                            peer->set_sha256(in.expected_);
                    }
                    else
                        req.set_source(in.source_);
                    if (in.resume_)
                    {
                        auto* d = req.mutable_recovery();
                        d->set_directory(in.destination_);
                        d->set_delta(in.delta_);
                        d->set_policy(std::string(comparisonName(in.conflict_)));
                        d->set_previous_task(in.previous_task_);
                    }
                    else if (in.incremental_)
                    {
                        auto* d = in.delta_ ? req.mutable_delta() : req.mutable_incremental();
                        d->set_directory(in.destination_);
                        d->set_policy(std::string(comparisonName(in.conflict_)));
                    }
                    else
                        skipwire::setDestination(req, in.conflict_, in.destination_);
                    req.set_display_name(in.display_name_);
                    if (in.hello_bytes_ ||
                        (!in.proxy_type_.empty() &&
                         (in.pull_port_ || in.peer_grpc_port_ || in.verified_https_port_)))
                    {
                        auto* route = req.mutable_outbound();
                        auto* address = req.has_peer_archive()
                                            ? req.mutable_peer_archive()->mutable_host()
                                            : req.mutable_source();
                        route->mutable_address()->swap(*address);
                        if (!in.proxy_type_.empty())
                            setProxy(in, *route->mutable_proxy());
                        if (in.hello_bytes_)
                            route->set_tls_hello_record_bytes(*in.hello_bytes_);
                    }
                    else if (!in.proxy_type_.empty())
                        setProxy(in, *req.mutable_proxy());
                    return req;
                }
                auto preflight(const tx::TaskRequest& in, const std::string& id)
                    -> cobalt::task<tx::PreflightReport>
                {
                    pb::ArchivePreflightReport res;
                    if (in.kind_ == tx::TaskKind::batch_upload)
                    {
                        auto req = uploadRequest(in, {});
                        req.set_compare_content(in.compare_content_);
                        co_await unary(&Stub::async::PreflightBatchUpload, req, res, id);
                    }
                    else
                    {
                        auto req = extractionRequest(in, {});
                        req.set_compare_content(in.compare_content_);
                        co_await unary(&Stub::async::PreflightDownloadAndExtract, req, res, id);
                    }
                    co_return decodeReport(res);
                }
                auto call(TaskAction action, const tx::TaskRequest& in)
                    -> cobalt::task<tx::TaskList>
                {
                    tx::TaskList result;
                    if (action == TaskAction::list)
                    {
                        pb::ListTransferTasksRequest req;
                        pb::ListTransferTasksResponse res;
                        co_await unary(&Stub::async::ListTransferTasks, req, res);
                        for (const auto& item : res.tasks())
                            result.push_back(decode(item));
                        co_return result;
                    }
                    const auto id = tx::binary(in.id_, 16);
                    pb::TransferTask res;
                    if (action == TaskAction::verify)
                    {
                        pb::VerifyTransferTaskRequest req;
                        req.set_task_id(id);
                        req.set_receipt_id(in.receipt_id_);
                        if (in.hello_bytes_ || !in.proxy_type_.empty())
                        {
                            auto* route = req.mutable_outbound();
                            route->set_address(in.host_);
                            if (in.hello_bytes_)
                                route->set_tls_hello_record_bytes(*in.hello_bytes_);
                            if (!in.proxy_type_.empty())
                                setProxy(in, *route->mutable_proxy());
                        }
                        else
                            req.set_host(in.host_);
                        req.set_username(in.username_);
                        req.set_token(in.token_);
                        co_await unary(&Stub::async::VerifyTransferTask, req, res);
                    }
                    else if (action != TaskAction::start)
                    {
                        pb::TransferTaskReference req;
                        req.set_task_id(id);
                        if (action == TaskAction::stop)
                            co_await unary(&Stub::async::StopTransferTask, req, res);
                        else
                            co_await unary(&Stub::async::GetTransferTask, req, res);
                    }
                    else if (in.kind_ == tx::TaskKind::batch_upload)
                    {
                        auto req = uploadRequest(in, id);
                        if (in.limit_)
                        {
                            req.set_limit_bytes_per_second(*in.limit_);
                            co_await unary(&Stub::async::StartLimitedBatchUpload, req, res);
                        }
                        else
                            co_await unary(&Stub::async::StartBatchUpload, req, res);
                    }
                    else
                    {
                        auto req = extractionRequest(in, id);
                        if (in.limit_)
                        {
                            req.set_limit_bytes_per_second(*in.limit_);
                            co_await unary(&Stub::async::StartLimitedDownloadAndExtract, req, res);
                        }
                        else
                            co_await unary(&Stub::async::StartDownloadAndExtract, req, res);
                    }
                    result.push_back(decode(res));
                    co_return result;
                }
        };
    } // namespace
    auto taskChannel(const client::ClientOptions& options, const std::string& token)
        -> transfer::TaskChannel
    {
        return pro::make_proxy<transfer::TaskTransport, Channel>(options, token);
    }
} // namespace netdisk::service::grpc
