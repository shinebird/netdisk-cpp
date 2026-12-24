#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk-cpp/service/grpc/ServerStatus.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <agrpc/client_callback.hpp>
#include <agrpc/reactor_ptr.hpp>

#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>

#include <grpcpp/create_channel.h>

namespace netdisk::service::grpc
{
    auto serverStatus(const client::ClientOptions& options, const std::string& token)
        -> boost::cobalt::task<runtime::ServerStatus>
    {
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        auto stub = pb::Transfer::NewStub(createChannel(options, true));
        auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
        pb::GetServerStatusRequest request;
        pb::GetServerStatusResponse result;
        auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
        op->context().AddMetadata("authorization", "Bearer " + token);
        op->context().set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
        op->start(&pb::Transfer::Stub::async::GetServerStatus, stub->async(), request, result);
        std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
        auto status = co_await op->wait_for_finish(cobalt::use_op);
        if (status.error_code() == ::grpc::PERMISSION_DENIED)
            throw std::runtime_error("Administrator required");
        if (status.error_code() == ::grpc::UNIMPLEMENTED)
            throw std::runtime_error("Server status unsupported");
        if (!status.ok())
            throw std::runtime_error("Server status failed (gRPC " +
                                     std::to_string(status.error_code()) + ")");
        co_return status_wire::decode(result);
    }
} // namespace netdisk::service::grpc
