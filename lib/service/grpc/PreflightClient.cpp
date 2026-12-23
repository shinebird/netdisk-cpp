#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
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
                    auto url = boost::urls::parse_uri(options.server_).value();
                    auto target =
                        std::string(url.encoded_host()) + ":" + std::to_string(options.grpc_port_);
                    ::grpc::ChannelArguments args;
                    args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
                    stub_ = pb::Transfer::NewStub(::grpc::CreateCustomChannel(
                        target, ::grpc::SslCredentials({options.trust_.pem(), {}, {}}), args));
                }
                auto scan(const tx::ArchiveRequest& selection, const tx::ManifestSink& sink)
                    -> cobalt::task<tx::PreflightReport> override
                {
                    pb::PreflightArchiveSourceRequest request;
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
                            if (msg.has_summary())
                                result = decodeReport(msg.summary());
                            else if (sink && msg.entries_size())
                            {
                                auto entries = decodeEntries(msg.entries());
                                co_await sink(entries);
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
                    if (check.conflict_ == utils::compression::ArchiveConflictPolicy::skip)
                        request.set_skip_existing_directory(check.directory_);
                    else
                        request.set_directory(check.directory_);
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
