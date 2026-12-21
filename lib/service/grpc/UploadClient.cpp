#include "netdisk-cpp/service/grpc/UploadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTask.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <exception>
#include <limits>
#include <type_traits>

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
        using tx::Operation;
        using tx::Reply;
        using tx::Transfer;

        void checkStatus(const ::grpc::Status& status)
        {
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case OK:
                return;
            case UNAUTHENTICATED:
                throw std::runtime_error("Login expired; sign in again");
            case INVALID_ARGUMENT:
                throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
            case PERMISSION_DENIED:
                throw tx::UploadError(tx::Issue::denied, "Upload denied");
            case RESOURCE_EXHAUSTED:
                throw tx::UploadError(tx::Issue::limit, "Upload limit exceeded");
            case ALREADY_EXISTS:
                throw tx::UploadError(tx::Issue::exists, "File already exists");
            case UNAVAILABLE:
            case DEADLINE_EXCEEDED:
            case ABORTED:
                throw tx::Retryable("Retryable gRPC failure");
            default:
                throw std::runtime_error("Upload gRPC error " +
                                         std::to_string(static_cast<int>(status.error_code())));
            }
        }
        auto receipt(const pb::UploadReceipt& response) -> Reply
        {
            Reply r;
            r.id_ = response.upload_id();
            r.size_ = r.offset_ = response.bytes_written();
            r.committed_ = response.committed_at_ms();
            r.digest_ = response.sha256();
            r.state_ = "COMMITTED";
            return r;
        }
        auto describe(const pb::UploadStatus& response) -> Reply
        {
            Reply r;
            r.id_ = response.upload_id();
            r.state_ = response.state();
            r.name_ = response.file_name();
            r.directory_ = response.directory();
            r.size_ = response.file_size();
            r.offset_ = response.committed_offset();
            r.verified_ = response.verified_bytes();
            r.prefix_ = response.prefix_sha256();
            if (response.has_receipt())
            {
                auto original = receipt(response.receipt());
                if (original.id_ != r.id_ || original.size_ != r.size_)
                    throw std::runtime_error("Wrong receipt");
                r.digest_ = std::move(original.digest_);
                r.committed_ = original.committed_;
            }
            return r;
        }
        void setFile(const tx::LocalUpload& t, pb::UploadHeader& header)
        {
            header.set_directory(t.directory_);
            header.set_file_name(t.name_);
            header.set_file_size(t.size_);
            header.set_confirmed(t.confirmed_);
        }

        class Client
        {
                std::unique_ptr<Stub> stub_;
                std::string token_;
                std::stop_token stop_;
                void configure(::grpc::ClientContext& ctx, int seconds) const
                {
                    ctx.AddMetadata("authorization", "Bearer " + token_);
                    ctx.set_deadline(std::chrono::system_clock::now() +
                                     std::chrono::seconds(seconds));
                }
                template <class In, class Out>
                auto unary(void (Stub::async::*method)(::grpc::ClientContext*, const In*, Out*,
                                                       ::grpc::ClientUnaryReactor*),
                           const In& input, Out& output) -> cobalt::task<void>
                {
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    configure(op->context(), 60);
                    op->start(method, stub_->async(), input, output);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    checkStatus(status);
                }

                template <class In, class Out>
                auto stream(void (Stub::async::*method)(::grpc::ClientContext*, Out*,
                                                        ::grpc::ClientWriteReactor<In>*),
                            Transfer& x, Out& output) -> cobalt::task<void>
                {
                    constexpr bool plain = std::is_same_v<In, pb::UploadFileRequest>;
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientWriteReactor<In>>(ex);
                    configure(op->context(), plain ? 7200 : 180);
                    const auto& task = x.task_;
                    const auto start = x.source_->offset();
                    const auto length = plain ? task.size_ : x.source_->data().size();
                    In msg;
                    if constexpr (plain)
                        setFile(task, *msg.mutable_header());
                    else
                    {
                        msg.mutable_header()->set_upload_id(task.id_);
                        msg.mutable_header()->set_offset(start);
                    }
                    auto send = [&]() -> cobalt::task<bool>
                    {
                        op->initiate_write(msg);
                        co_return co_await op->wait_for_write(cobalt::use_op);
                    };
                    std::exception_ptr failure;
                    op->start(method, stub_->async(), output);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    bool ok = false;
                    try
                    {
                        ok = co_await send();
                        std::uint64_t sent = 0;
                        while (ok && sent < length)
                        {
                            x.check();
                            std::string_view bytes;
                            if constexpr (plain)
                                bytes = co_await x.read(tx::chunk_bytes);
                            else
                                bytes = x.source_->data().substr(static_cast<std::size_t>(sent),
                                                                 x.chunk_);
                            auto* chunk = msg.mutable_chunk();
                            chunk->set_offset(start + sent);
                            chunk->set_data(bytes.data(), bytes.size());
                            ok = co_await send();
                            if (ok)
                            {
                                sent += bytes.size();
                                x.progress("sending", start + sent, start);
                            }
                        }
                        if (ok)
                        {
                            x.check();
                            if constexpr (plain)
                                msg.mutable_commit();
                            else
                            {
                                auto* digest = msg.mutable_part_digest();
                                digest->set_offset(start);
                                digest->set_length(length);
                                digest->set_sha256(x.source_->part());
                            }
                            ok = co_await send();
                        }
                        if (ok)
                        {
                            op->initiate_writes_done();
                            ok = co_await op->wait_for_writes_done(cobalt::use_op);
                        }
                    }
                    catch (...)
                    {
                        failure = std::current_exception();
                        op->context().TryCancel();
                    }
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (failure)
                        std::rethrow_exception(failure);
                    checkStatus(status);
                    if (!ok)
                        throw tx::Retryable("gRPC write interrupted");
                }

            public:
                Client(const client::ClientOptions& options, const std::string& token)
                    : token_(token), stop_(options.stop_)
                {
                    if (!options.grpc_port_)
                        throw std::invalid_argument("Missing --grpc-port");
                    const auto url = boost::urls::parse_uri(options.server_).value();
                    auto target =
                        std::string(url.encoded_host()) + ":" + std::to_string(options.grpc_port_);
                    stub_ = pb::Transfer::NewStub(
                        ::grpc::CreateChannel(target, ::grpc::SslCredentials({})));
                }
                auto exchange(Operation op, Transfer& x) -> cobalt::task<Reply>
                {
                    x.check();
                    const auto& t = x.task_;
                    if (op == Operation::capabilities)
                    {
                        pb::GetCapabilitiesRequest input;
                        pb::GetCapabilitiesResponse caps;
                        co_await unary(&Stub::async::GetCapabilities, input, caps);
                        if (caps.version() != 1)
                            throw std::runtime_error("Unsupported gRPC version");
                        Reply r;
                        r.ordinary_ = caps.upload_file();
                        if (caps.has_resumable_upload())
                        {
                            auto& c = caps.resumable_upload();
                            if (!c.max_chunk_bytes() || !c.checkpoint_bytes() ||
                                c.checkpoint_bytes() > std::numeric_limits<unsigned>::max())
                                throw std::runtime_error("Invalid gRPC capabilities");
                            r.checkpoint_ = static_cast<unsigned>(c.checkpoint_bytes());
                            r.chunk_ = c.max_chunk_bytes();
                            r.cross_ = c.cross_protocol();
                        }
                        co_return r;
                    }
                    if (op == Operation::ordinary)
                    {
                        pb::UploadFileResponse response;
                        co_await stream(&Stub::async::UploadFile, x, response);
                        Reply r;
                        r.state_ = "UPLOADED";
                        r.size_ = r.offset_ = response.bytes_written();
                        co_return r;
                    }
                    if (op == Operation::commit)
                    {
                        pb::CommitUploadRequest input;
                        input.set_upload_id(t.id_);
                        input.set_sha256(t.digest_);
                        pb::UploadReceipt out;
                        co_await unary(&Stub::async::CommitUpload, input, out);
                        co_return receipt(out);
                    }
                    pb::UploadStatus out;
                    if (op == Operation::begin)
                    {
                        pb::BeginUploadRequest input;
                        input.set_request_id(tx::binary(t.task_, 16));
                        input.set_digest_mode(pb::STREAMING);
                        setFile(t, *input.mutable_file());
                        co_await unary(&Stub::async::BeginUpload, input, out);
                    }
                    else if (op == Operation::write)
                    {
                        co_await stream(&Stub::async::WriteUpload, x, out);
                    }
                    else
                    {
                        pb::UploadReference input;
                        input.set_upload_id(t.id_);
                        if (op == Operation::status)
                            co_await unary(&Stub::async::GetUploadStatus, input, out);
                        else
                            co_await unary(&Stub::async::AbortUpload, input, out);
                    }
                    co_return describe(out);
                }
        };
    } // namespace
    struct UploadSession : Client
    {
            using Client::Client;
    };

    auto upload(Transfer& transfer, const client::Request& request, const std::string& token,
                std::shared_ptr<UploadSession>& session) -> cobalt::task<client::Result>
    {
        if (!session)
            session = std::make_shared<UploadSession>(transfer.options_, token);
        auto& peer = *session;
        co_return co_await tx::runUpload(pro::make_proxy_view<tx::UploadTransport>(peer), transfer,
                                         request);
    }
} // namespace netdisk::service::grpc
