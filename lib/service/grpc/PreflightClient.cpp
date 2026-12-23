#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ArchiveConflict.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <stdexcept>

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
        namespace tx = transfer;
        namespace cobalt = boost::cobalt;
        namespace pb = netdisk::transfer::v1;
        using Stub = pb::Transfer::Stub;
        struct Peer final : tx::RemotePreflight
        {
                const client::ClientOptions& options_;
                const std::string& token_;
                std::unique_ptr<Stub> stub_;
                Peer(const client::ClientOptions& options, const std::string& token)
                    : options_(options), token_(token)
                {
                    stub_ = pb::Transfer::NewStub(createChannel(options, true));
                }
                auto probe(const tx::FileProbe& q) -> cobalt::task<tx::FileProbeReply> override
                {
                    pb::PreflightDeltaUploadRequest open;
                    pb::PreflightUploadSignaturesRequest page;
                    pb::PreflightFileReply out;
                    auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    if (q.action_ == "open")
                    {
                        open.set_directory(q.directory_);
                        open.set_file_name(q.name_);
                        open.set_file_size(q.size_);
                        open.set_confirmed(q.confirmed_);
                        op->start(&Stub::async::PreflightDeltaUpload, stub_->async(), open, out);
                    }
                    else
                    {
                        page.set_preflight_id(q.id_);
                        page.set_first_block(q.first_);
                        page.set_action(q.action_);
                        op->start(&Stub::async::GetPreflightUploadSignatures, stub_->async(), page,
                                  out);
                    }
                    std::stop_callback cancel(options_.stop_, [&] { op->context().TryCancel(); });
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (!status.ok())
                        throw std::runtime_error(status.error_code() == ::grpc::UNIMPLEMENTED
                                                     ? "PEER_UNSUPPORTED"
                                                     : "Upload preflight failed");
                    tx::accumulate(exchange_bytes_,
                                   open.ByteSizeLong() + page.ByteSizeLong() + out.ByteSizeLong());
                    tx::FileProbeReply r{out.preflight_id(), out.signatures(), out.issue(),
                                         out.basis_size(), out.exists()};
                    if (out.has_available_bytes())
                        r.available_ = out.available_bytes();
                    co_return r;
                }
                auto exchange(std::string_view action, const tx::IncrementalFrame& frame)
                    -> cobalt::task<tx::IncrementalFrame> override
                {

                    pb::ArchiveIncrementalFrame request, response;
                    encodeFrame(frame, request);
                    auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    if (action == "resume/open")
                        op->start(&Stub::async::OpenArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "resume/prepare")
                        op->start(&Stub::async::PrepareArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "resume/status")
                        op->start(&Stub::async::GetArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "resume/checkpoints")
                        op->start(&Stub::async::ListArchiveCheckpoints, stub_->async(), request,
                                  response);
                    else if (action == "resume/pause")
                        op->start(&Stub::async::PauseArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "resume/abort")
                        op->start(&Stub::async::AbortArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "resume/preflight")
                        op->start(&Stub::async::PreflightArchiveResume, stub_->async(), request,
                                  response);
                    else if (action == "preflight/open")
                        op->start(&Stub::async::OpenIncrementalPreflight, stub_->async(), request,
                                  response);
                    else if (action == "preflight/finish")
                        op->start(&Stub::async::FinishIncrementalPreflight, stub_->async(), request,
                                  response);
                    else if (action == "open")
                        op->start(&Stub::async::OpenArchiveIncremental, stub_->async(), request,
                                  response);
                    else if (action == "step")
                        op->start(&Stub::async::AdvanceArchiveIncremental, stub_->async(), request,
                                  response);
                    else if (action == "seal")
                        op->start(&Stub::async::SealArchiveIncremental, stub_->async(), request,
                                  response);
                    else if (action == "status")
                        op->start(&Stub::async::GetArchiveIncrementalStatus, stub_->async(),
                                  request, response);
                    else if (action == "cancel")
                        op->start(&Stub::async::CancelArchiveIncremental, stub_->async(), request,
                                  response);
                    else
                        throw std::invalid_argument("Invalid incremental operation");
                    std::stop_callback cancel(options_.stop_, [&] { op->context().TryCancel(); });
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (!status.ok())
                        throw std::runtime_error(status.error_code() == ::grpc::UNIMPLEMENTED
                                                     ? "PEER_UNSUPPORTED"
                                                     : "Incremental request failed");
                    tx::accumulate(exchange_bytes_,
                                   request.ByteSizeLong() + response.ByteSizeLong());
                    if (frame.phase_ == "signature" || frame.phase_ == "delta-plan")
                        tx::accumulate(encoded_pages_, frame.page_.size());
                    if (response.phase() == "signature" || response.phase() == "delta-plan")
                        tx::accumulate(encoded_pages_, response.page().size());
                    co_return decodeFrame(response);
                }
                auto scan(const tx::ArchiveRequest& selection, const tx::ManifestSink& sink)
                    -> cobalt::task<tx::PreflightReport> override
                {
                    pb::PreflightArchiveSourceRequest request;
                    request.set_compare_content(content_);
                    request.set_include_manifest(static_cast<bool>(sink));
                    auto& input = *request.mutable_selection();
                    linkwire::writeSelection(selection, input);
                    if (input.has_linked())
                        linkwire::encode(linkwire::Mode::strict,
                                         *input.mutable_linked()->mutable_options());
                    input.set_method(selection.method_);
                    input.set_codec(selection.codec_);
                    if (selection.level_)
                        input.set_level(*selection.level_);
                    auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
                    pb::ArchivePreflightEvent msg;
                    auto op =
                        agrpc::make_reactor<agrpc::ClientReadReactor<pb::ArchivePreflightEvent>>(
                            ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    if (!session_id_.empty())
                        op->context().AddMetadata("netdisk-preflight-id", session_id_);
                    op->start(&Stub::async::PreflightArchiveSource, stub_->async(), request);
                    std::stop_callback cancel(options_.stop_, [&] { op->context().TryCancel(); });
                    std::exception_ptr error;
                    std::optional<tx::PreflightReport> result;
                    try
                    {
                        for (;;)
                        {
                            op->initiate_read(msg);
                            if (!(co_await op->wait_for_read(cobalt::use_op)))
                                break;
                            if (result || msg.ByteSizeLong() > tx::manifest_bytes ||
                                (msg.has_summary() && msg.entries_size()))
                                throw std::runtime_error("Invalid manifest");

                            if (content_ && msg.content_version() != 1)
                                throw std::runtime_error("Unsupported content comparison");
                            if (!batch_token_.empty())
                            {
                                if (!msg.digest_batch() || msg.batch_token() != batch_token_ ||
                                    msg.entries_size() || msg.has_summary())
                                    throw std::runtime_error("Invalid digest batch");
                                auto values = decodeDigests(msg.digests());
                                co_await receive_digests_(values);
                                batch_token_.clear();
                            }
                            else if (msg.digest_batch() || msg.digests_size())
                                throw std::runtime_error("Unexpected digest batch");
                            else if (msg.has_summary())
                                result = decodeReport(msg.summary());
                            else if (sink && msg.entries_size())
                            {
                                auto entries = decodeEntries(msg.entries());
                                co_await sink(entries);
                                if (content_)
                                {
                                    batch_token_ = msg.batch_token();
                                    if (batch_token_.size() != 16)
                                        throw std::runtime_error("Invalid batch token");
                                    pb::SelectArchivePreflightEntriesRequest select;
                                    pb::ArchivePreflightStatus response;
                                    select.set_preflight_id(tx::binary(session_id_, 16));
                                    select.set_batch_token(batch_token_);
                                    for (auto i : selected_)
                                        select.add_indexes(i);
                                    auto control =
                                        agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                                    control->context().AddMetadata("authorization",
                                                                   "Bearer " + token_);
                                    control->context().set_deadline(
                                        std::chrono::system_clock::now() +
                                        std::chrono::seconds(60));
                                    control->start(&Stub::async::SelectArchivePreflightEntries,
                                                   stub_->async(), select, response);
                                    std::stop_callback interrupt(
                                        options_.stop_, [&] { control->context().TryCancel(); });
                                    auto ack = co_await control->wait_for_finish(cobalt::use_op);
                                    if (!ack.ok() ||
                                        response.preflight_id() != select.preflight_id() ||
                                        response.content_version() != 1)
                                        throw std::runtime_error("Selection rejected");
                                }
                            }
                        }
                    }
                    catch (...)
                    {
                        error = std::current_exception();
                        op->context().TryCancel();
                    }
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (error)
                        std::rethrow_exception(error);
                    if (status.error_code() == ::grpc::UNIMPLEMENTED)
                        co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
                    if (!status.ok() || !result)
                        throw std::runtime_error("Archive source preflight failed");
                    co_return std::move(*result);
                }
                auto inspect(const tx::DestinationCheck& check, const tx::Manifest& entries)
                    -> cobalt::task<tx::PreflightReport> override
                {
                    pb::PreflightArchiveDestinationRequest request;
                    skipwire::setDirectory(request, check.conflict_, check.directory_);
                    request.set_method(check.method_);
                    request.set_codec(check.codec_);
                    if (check.level_)
                        request.set_level(*check.level_);
                    request.set_confirmed(check.conflict_ ==
                                          utils::compression::ArchiveConflictPolicy::overwrite);
                    request.set_links(tx::linkMode(check.links_));
                    encodeEntries(entries, *request.mutable_entries());
                    pb::ArchivePreflightReport report;
                    auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    if (content_)
                    {
                        op->context().AddMetadata("netdisk-preflight-id", session_id_);
                        if (batch_token_.empty())
                            request.set_content_mode("probe");
                        else
                        {
                            request.Clear();
                            request.set_content_mode("compare");
                            request.set_batch_token(tx::binary(batch_token_, 16));
                            encodeDigests(reply_, *request.mutable_digests());
                        }
                    }
                    else
                        op->context().set_deadline(std::chrono::system_clock::now() +
                                                   std::chrono::seconds(60));
                    op->start(&Stub::async::PreflightArchiveDestination, stub_->async(), request,
                              report);
                    std::stop_callback cancel(options_.stop_, [&] { op->context().TryCancel(); });
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (status.error_code() == ::grpc::UNIMPLEMENTED)
                        co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
                    if (!status.ok())
                        throw std::runtime_error("Archive destination preflight failed");
                    co_return decodeReport(report);
                }
        };
    } // namespace
    auto preflightControl(const client::ClientOptions& options, const std::string& token,
                          std::string_view action, const std::string& value)
        -> cobalt::task<std::optional<tx::PreflightProgress>>
    {
        Peer peer(options, token);
        auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
        auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
        op->context().AddMetadata("authorization", "Bearer " + token);
        op->context().set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
        pb::ArchivePreflightStatus response;
        pb::OpenArchivePreflightRequest open;
        pb::ArchivePreflightReference reference;
        if (action == "open")
        {
            open.set_kind(value);
            op->start(&Stub::async::OpenArchivePreflight, peer.stub_->async(), open, response);
        }
        else
        {
            reference.set_preflight_id(tx::binary(value, 16));
            if (action == "status")
                op->start(&Stub::async::GetArchivePreflightStatus, peer.stub_->async(), reference,
                          response);
            else
                op->start(&Stub::async::CancelArchivePreflight, peer.stub_->async(), reference,
                          response);
        }
        std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
        auto status = co_await op->wait_for_finish(cobalt::use_op);
        if (action == "open" && status.error_code() == ::grpc::UNIMPLEMENTED)
            co_return std::nullopt;
        if (!status.ok())
            throw std::runtime_error("Preflight control failed");
        co_return decodeProgress(response);
    }
    auto preflightClient(const client::ClientOptions& options, const std::string& token)
        -> std::unique_ptr<transfer::RemotePreflight>
    {
        return std::make_unique<Peer>(options, token);
    }
} // namespace netdisk::service::grpc
