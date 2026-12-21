#include "netdisk-cpp/service/grpc/DownloadClient.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <exception>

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
                const auto url = boost::urls::parse_uri(options.server_).value();
                const auto target =
                    std::string(url.encoded_host()) + ":" + std::to_string(options.grpc_port_);
                stub_ = pb::Transfer::NewStub(
                    ::grpc::CreateChannel(target, ::grpc::SslCredentials({})));
            }

            auto receive(tx::DownloadTransfer& x) -> cobalt::task<void>
            {
                const auto& record = x.sink_.record();
                pb::DownloadFileRequest request;
                request.set_path(record.remote_);
                if (!record.version_.empty())
                    request.set_if_version(record.version_);
                if (record.confirmed_)
                    request.mutable_range()->set_first(record.confirmed_);
                pb::DownloadFileResponse message;
                auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                auto op =
                    agrpc::make_reactor<agrpc::ClientReadReactor<pb::DownloadFileResponse>>(ex);
                op->context().AddMetadata("authorization", "Bearer " + token_);
                op->context().set_deadline(std::chrono::system_clock::now() +
                                           std::chrono::hours(2));
                op->start(&Stub::async::DownloadFile, stub_->async(), request);
                std::stop_callback cancel(x.options_.stop_, [&] { op->context().TryCancel(); });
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
                            const auto& h = message.header();
                            if (h.version().empty())
                                throw std::runtime_error("Missing file version");
                            co_await x.begin(h.file_size(), h.offset(), h.length(), h.version());
                        }
                        else if (message.has_chunk())
                        {
                            const auto& chunk = message.chunk();
                            co_await x.write(chunk.offset(), chunk.data());
                        }
                        else
                            throw std::runtime_error("Invalid download message");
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
                checkDownload(status, !record.version_.empty());
            }
    };
    auto download(tx::DownloadTransfer& x, const std::string& token,
                  std::shared_ptr<DownloadSession>& session) -> cobalt::task<client::DownloadResult>
    {
        if (!session)
            session = std::make_shared<DownloadSession>(x.options_, token);
        co_return co_await tx::runDownload(pro::make_proxy_view<tx::DownloadTransport>(*session),
                                           x);
    }
} // namespace netdisk::service::grpc
