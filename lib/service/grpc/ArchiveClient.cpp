#include "netdisk-cpp/service/grpc/ArchiveClient.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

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
                auto receive(tx::ArchiveTransfer& x) -> cobalt::task<void>
                {
                    const auto url = boost::urls::parse_uri(x.options_.server_).value();
                    const auto target = std::string(url.encoded_host()) + ":" +
                                        std::to_string(x.options_.grpc_port_);
                    auto stub = pb::Transfer::NewStub(::grpc::CreateChannel(
                        target, ::grpc::SslCredentials({x.options_.trust_.pem(), {}, {}})));
                    pb::DownloadArchiveRequest request;
                    for (const auto& path : x.request_.paths_)
                        request.add_paths(path);
                    request.set_method(x.plan_.profile_->method_);
                    request.set_codec(x.plan_.profile_->codec_);
                    request.set_level(x.plan_.level_);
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

                    if (!status.ok())
                        throw std::runtime_error("Archive download failed with gRPC status " +
                                                 std::to_string(status.error_code()));
                }
        };
    } // namespace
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
