#include "netdisk-cpp/service/grpc/ArchiveClient.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <exception>
#include <stop_token>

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
        namespace tx = netdisk::service::transfer;
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        namespace asio = boost::asio;
        using Stub = pb::Transfer::Stub;

        struct ArchivePeer
        {
                const std::string& token_;
                tx::TaskSession* task_{};

                auto checkCapabilities(Stub& stub, tx::ArchiveTransfer& x, std::size_t bytes)
                    -> cobalt::task<void>
                {
                    pb::GetCapabilitiesRequest request;
                    pb::GetCapabilitiesResponse response;
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    op->context().set_deadline(std::chrono::system_clock::now() +
                                               std::chrono::seconds(60));
                    op->start(&Stub::async::GetCapabilities, stub.async(), request, response);
                    std::stop_callback cancel(x.stop(), [&] { op->context().TryCancel(); });
                    const auto status = co_await op->wait_for_finish(cobalt::use_op);
                    const auto& tree = response.archive_tree();
                    if (status.ok() && response.version() == 1 && response.download_archive() &&
                        (!x.plan_.links_ || linkwire::supports(response.archive_links(), false,
                                                               x.plan_.profile_->method_)) &&
                        (!x.request_.base_path_ ||
                         (tree.version() == tx::archive_tree_version &&
                          tree.max_selections() >= x.request_.paths_.size() &&
                          tree.max_request_bytes() >= bytes)))
                    {
                        for (const auto& p : response.download())
                            if (p.method() == x.plan_.profile_->method_ &&
                                p.codec() == x.plan_.profile_->codec_ &&
                                p.min_level() <= x.plan_.level_ && x.plan_.level_ <= p.max_level())
                                co_return;
                    }
                    if (task_)
                        task_->rejected_ = status.ok() ||
                                           status.error_code() == ::grpc::UNAUTHENTICATED ||
                                           status.error_code() == ::grpc::PERMISSION_DENIED;
                    throw std::runtime_error("Archive capability check failed");
                }

                auto receive(tx::ArchiveTransfer& x) -> cobalt::task<void>
                {
                    const auto url = boost::urls::parse_uri(x.options_.server_).value();
                    const auto target = std::string(url.encoded_host()) + ":" +
                                        std::to_string(x.options_.grpc_port_);
                    ::grpc::ChannelArguments args;
                    if (task_)
                        args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
                    auto stub = pb::Transfer::NewStub(::grpc::CreateCustomChannel(
                        target, ::grpc::SslCredentials({x.options_.trust_.pem(), {}, {}}), args));
                    pb::DownloadArchiveRequest request;
                    const auto& base = x.request_.base_path_;
                    if (x.input_.plan_)
                        encodeTicket(x.input_.plan_->key_, *request.mutable_incremental());
                    else
                        linkwire::writeSelection(x.request_, request);
                    if (request.has_linked())
                        linkwire::encode(linkwire::Mode::strict,
                                         *request.mutable_linked()->mutable_options());
                    request.set_method(x.plan_.profile_->method_);
                    request.set_codec(x.plan_.profile_->codec_);
                    request.set_level(x.plan_.level_);
                    if ((base || x.plan_.links_) &&
                        request.ByteSizeLong() > tx::archive_request_bytes)
                        throw std::invalid_argument("Archive request too large");
                    if (task_ || base || x.plan_.links_)
                        co_await checkCapabilities(*stub, x, request.ByteSizeLong());
                    pb::DownloadArchiveResponse message;
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op =
                        agrpc::make_reactor<agrpc::ClientReadReactor<pb::DownloadArchiveResponse>>(
                            ex);
                    op->context().AddMetadata("authorization", "Bearer " + token_);
                    op->start(&Stub::async::DownloadArchive, stub->async(), request);
                    std::stop_callback cancel(x.stop(), [&] { op->context().TryCancel(); });
                    std::exception_ptr failure;
                    try
                    {
                        for (;;)
                        {
                            message.Clear();
                            op->initiate_read(message);
                            if (!co_await op->wait_for_read(cobalt::use_op))
                                break;

                            if (message.has_header())
                            {
                                const auto& header = message.header();
                                if (header.plan_sha256() != (x.input_.plan_
                                                                 ? x.input_.plan_->key_.digest_
                                                                 : std::string{}) ||
                                    header.relative_paths() != base.has_value() ||
                                    header.preserve_links() != x.plan_.links_)
                                    throw std::runtime_error("Unexpected archive layout");
                                if (header.extension() != x.plan_.profile_->extension_)
                                    throw std::runtime_error("Unexpected archive extension");
                                x.accept(header.method(), header.codec(), header.level());
                            }
                            else if (message.has_chunk())
                            {
                                const auto& chunk = message.chunk();
                                co_await x.write(chunk.offset(), chunk.data());
                            }
                            else
                                throw std::runtime_error("Invalid archive message");
                        }
                    }
                    catch (...)
                    {
                        failure = std::current_exception();
                        op->context().TryCancel();
                    }
                    const auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (failure)
                        std::rethrow_exception(failure);

                    if (task_ && (status.error_code() == ::grpc::UNAUTHENTICATED ||
                                  status.error_code() == ::grpc::PERMISSION_DENIED ||
                                  status.error_code() == ::grpc::NOT_FOUND ||
                                  status.error_code() == ::grpc::INVALID_ARGUMENT))
                        task_->rejected_ = true;
                    if (!status.ok())
                        throw std::runtime_error("Archive download failed with gRPC status " +
                                                 std::to_string(status.error_code()));
                }
        };
    } // namespace
    auto readTaskArchive(tx::ArchiveTransfer& x, const std::string& token, tx::TaskSession& session)
        -> cobalt::task<void>
    {
        ArchivePeer peer{token, &session};
        co_await peer.receive(x);
    }

    auto extractArchive(tx::ArchiveTransfer& x, const std::string& token)
        -> cobalt::task<client::ExtractionResult>
    {
        ArchivePeer peer{token};
        co_return co_await tx::runExtraction(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }

    auto downloadArchive(tx::ArchiveTransfer& x, const std::string& token)
        -> cobalt::task<client::DownloadResult>
    {
        ArchivePeer peer{token};
        co_return co_await tx::runArchive(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }
} // namespace netdisk::service::grpc
