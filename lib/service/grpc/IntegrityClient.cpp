#include "netdisk-cpp/service/generic/integrity/IntegrityTransport.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk-cpp/service/grpc/Integrity.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <agrpc/client_callback.hpp>
#include <agrpc/reactor_ptr.hpp>

#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>

#include <grpcpp/create_channel.h>

namespace netdisk::service::grpc
{
    auto integrityExchange(const integrity::Endpoint& remote, integrity::Call& call)
        -> boost::cobalt::task<void>
    {
        namespace ig = integrity;
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        namespace codec = integrity_wire;
        using Stub = pb::Transfer::Stub;
        using A = ig::Action;
        auto& options = remote.options_;
        auto stub = pb::Transfer::NewStub(createChannel(options, true));
        auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
        auto action = call.action_;
        auto id = call.id_.empty() ? std::string{} : transfer::binary(call.id_, 16);
        if (call.receive_)
        {
            pb::IntegrityScan scan;
            pb::IntegritySelection digest;
            pb::IntegrityBatch msg;
            auto op = agrpc::make_reactor<agrpc::ClientReadReactor<pb::IntegrityBatch>>(ex);
            op->context().AddMetadata("authorization", "Bearer " + remote.token_);
            if (action == A::scan)
            {
                scan.set_verification_id(id);
                scan.set_root(call.root_);
                op->start(&Stub::async::ScanIntegrityEntries, stub->async(), scan);
            }
            else
            {
                digest.set_verification_id(id);
                digest.set_manifest_token(transfer::binary(call.select_->token_, 16));
                digest.set_selected_entries(call.select_->bits_);
                co_await remote.charge(true, digest.ByteSizeLong());
                op->start(&Stub::async::GetIntegrityDigests, stub->async(), digest);
            }
            std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
            std::exception_ptr error;
            try
            {
                for (;;)
                {
                    op->initiate_read(msg);
                    if (!co_await op->wait_for_read(cobalt::use_op))
                        break;
                    ig::require(msg.verification_id() == id);
                    co_await remote.charge(false, msg.ByteSizeLong());
                    auto batch = codec::decode(msg);
                    co_await (*call.receive_)(batch);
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
            if (!status.ok())
                throw std::runtime_error("Integrity gRPC stream failed");
            co_return;
        }
        pb::GetCapabilitiesRequest caps;
        pb::GetCapabilitiesResponse supported;
        pb::OpenIntegrityRequest open;
        pb::IntegrityRequest request;
        pb::IntegrityReference ref;
        ref.set_verification_id(id);
        pb::IntegrityReport report;
        pb::IntegrityProgress progress;
        auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
        op->context().AddMetadata("authorization", "Bearer " + remote.token_);
        if (action != A::run)
            op->context().set_deadline(std::chrono::system_clock::now() +
                                       std::chrono::seconds(action == A::cancel ? 5 : 60));
        switch (action)
        {
        case A::capabilities:
            op->start(&Stub::async::GetCapabilities, stub->async(), caps, supported);
            break;
        case A::open:
            op->start(&Stub::async::OpenIntegrityVerification, stub->async(), open, progress);
            break;
        case A::status:
            op->start(&Stub::async::GetIntegrityStatus, stub->async(), ref, progress);
            break;
        case A::cancel:
            op->start(&Stub::async::CancelIntegrityVerification, stub->async(), ref, progress);
            break;
        case A::run:
            request.set_verification_id(id);
            codec::encode(*call.request_, call.partner_, request);
            op->start(&Stub::async::RunIntegrityVerification, stub->async(), request, report);
            break;
        default:
            throw std::logic_error("Invalid integrity action");
        }
        std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
        auto status = co_await op->wait_for_finish(cobalt::use_op);
        if (!status.ok())
            throw std::runtime_error("Integrity gRPC request failed (" +
                                     std::to_string(status.error_code()) + ")");
        if (action == A::capabilities)
        {
            auto& cap = supported.integrity_verification();
            if (cap.version() != 1 || cap.algorithm() != "sha256" || !cap.file() ||
                !cap.directory() || !cap.links())
                throw std::runtime_error("PEER_UNSUPPORTED: integrity verification");
        }
        else if (action == A::run)
            call.report_ = codec::decode(report);
        else
            call.progress_ = codec::decode(progress);
    }
} // namespace netdisk::service::grpc
