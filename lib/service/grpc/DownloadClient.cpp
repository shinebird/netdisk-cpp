#include "netdisk-cpp/service/grpc/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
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

        void checkDownload(const ::grpc::Status& status, bool versioned)
        {
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case OK:
                return;
            case UNAUTHENTICATED:
                throw std::runtime_error("Login expired");
            case NOT_FOUND:
                throw std::runtime_error("Remote file not found");
            case FAILED_PRECONDITION:
                if (!versioned)
                    throw std::runtime_error("Expected a regular file");
                throw tx::FileChanged{};
            case ABORTED:
                throw tx::FileChanged{};
            case DEADLINE_EXCEEDED:
            case UNAVAILABLE:
                throw tx::DownloadRetryable("Interrupted gRPC download");
            default:
                throw std::runtime_error("Download failed with gRPC status " +
                                         std::to_string(status.error_code()));
            }
        }
    } // namespace

    struct DownloadSession
    {
            std::string token_;
            std::unique_ptr<Stub> stub_;
            DownloadSession(const client::ClientOptions& options, const std::string& token)
                : token_(token)
            {
                stub_ = pb::Transfer::NewStub(createChannel(options));
            }

            template <class In, class Out>
            auto unary(void (Stub::async::*method)(::grpc::ClientContext*, const In*, Out*,
                                                   ::grpc::ClientUnaryReactor*),
                       const In& in, Out& out, std::stop_token stop) -> cobalt::task<void>
            {
                auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                op->context().AddMetadata("authorization", "Bearer " + token_);
                op->start(method, stub_->async(), in, out);
                std::stop_callback cancel(stop, [&] { op->context().TryCancel(); });
                auto status = co_await op->wait_for_finish(cobalt::use_op);
                checkDownload(status, true);
            }
            auto calculate(const client::ClientOptions& options, bool preview,
                           const tx::FileDeltaQuery& query) -> cobalt::task<tx::FileDeltaReply>
            {
                pb::GetCapabilitiesRequest info;
                pb::GetCapabilitiesResponse caps;
                co_await unary(&Stub::async::GetCapabilities, info, caps, options.stop_);
                if (preview && (!caps.delta_preflight().file_download() ||
                                caps.delta_preflight().version() != 1))
                    throw std::runtime_error("PEER_UNSUPPORTED");
                auto& d = caps.file_delta();
                if (d.version() != 1 || !d.download() || d.weak_algorithm() != "rollsum32" ||
                    d.strong_algorithm() != "sha256")
                    throw std::runtime_error("File delta unavailable");
                pb::FilePlanRequest in;
                pb::FilePlanReply out;
                in.set_path(query.path_);
                in.set_if_version(query.version_);
                in.set_basis_size(query.basis_size_);
                in.set_signatures(query.signatures_);
                co_await unary(&Stub::async::PlanDeltaDownload, in, out, options.stop_);
                co_return tx::FileDeltaReply{out.version(),
                                             out.file_size(),
                                             std::move(*out.mutable_instructions()),
                                             out.fallback_reason(),
                                             out.scanned_bytes(),
                                             in.ByteSizeLong() + out.ByteSizeLong()};
            }

            auto plan(tx::DownloadTransfer& x, const tx::FileDeltaQuery& query)
                -> cobalt::task<tx::FileDeltaReply>
            {
                return calculate(x.options_, false, query);
            }
            auto receive(tx::DownloadTransfer& x) -> cobalt::task<void>
            {
                const auto& record = x.sink_.record();
                pb::DownloadFileRequest request;
                request.set_path(record.remote_);
                request.set_max_chunk_bytes(tx::stream_chunk_bytes);
                if (!record.version_.empty())
                    request.set_if_version(record.version_);
                if (x.range_end_)
                {
                    request.mutable_range()->set_first(x.range_start_);
                    request.mutable_range()->set_last(x.range_end_ - 1);
                }
                else if (record.confirmed_)
                    request.mutable_range()->set_first(record.confirmed_);
                pb::DownloadFileResponse message;
                auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                auto op =
                    agrpc::make_reactor<agrpc::ClientReadReactor<pb::DownloadFileResponse>>(ex);
                op->context().AddMetadata("authorization", "Bearer " + token_);
                op->start(&Stub::async::DownloadFile, stub_->async(), request);
                std::stop_callback cancel(x.options_.stop_, [&] { op->context().TryCancel(); });
                std::exception_ptr failure;
                tx::DownloadPipe pipe(x, tx::stream_chunk_bytes);
                try
                {
                    for (;;)
                    {
                        message.Clear();
                        if (x.header_)
                        {
                            auto recycled = pipe.takeBuffer(0);
                            if (recycled.capacity() > 0)
                                message.mutable_chunk()->mutable_data()->swap(recycled);
                        }
                        op->initiate_read(message);
                        if (!co_await op->wait_for_read(cobalt::use_op))
                            break;
                        if (message.has_header())
                        {
                            const auto& h = message.header();
                            if (h.version().empty())
                                throw std::runtime_error("Missing file version");
                            co_await x.begin(h.file_size(), h.offset(), h.length(), h.version());
                        }
                        else if (message.has_chunk())
                        {
                            auto& chunk = *message.mutable_chunk();
                            co_await pipe.push(chunk.offset(), std::move(*chunk.mutable_data()));
                        }
                        else
                            throw std::runtime_error("Invalid download message");
                    }
                    co_await pipe.flush();
                }
                catch (...)
                {
                    failure = std::current_exception();
                    op->context().TryCancel();
                }
                if (failure)
                {
                    try
                    {
                        co_await pipe.flush();
                    }
                    catch (...)
                    {
                    }
                }
                const auto status = co_await op->wait_for_finish(cobalt::use_op);
                if (failure)
                    std::rethrow_exception(failure);
                checkDownload(status, !record.version_.empty());
            }
    };
    auto inspectFilePlan(const client::ClientOptions& options, const std::string& token,
                         const transfer::FileDeltaQuery& query)
        -> boost::cobalt::task<transfer::FileDeltaReply>
    {
        DownloadSession peer(options, token);
        co_return co_await peer.calculate(options, true, query);
    }
    auto download(tx::DownloadTransfer& x, const std::string& token,
                  std::shared_ptr<DownloadSession>& session) -> cobalt::task<client::DownloadResult>
    {
        if (!session)
            session = std::make_shared<DownloadSession>(x.options_, token);
        co_return co_await tx::runDownload(pro::make_proxy_view<tx::DownloadTransport>(*session),
                                           x);
    }
} // namespace netdisk::service::grpc
