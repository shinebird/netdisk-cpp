#include "netdisk-cpp/controller/grpc/Controller.hpp"
#include "netdisk-cpp/service/grpc/Capabilities.hpp"

#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include <agrpc/reactor_ptr.hpp>
#include <agrpc/server_callback.hpp>

#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::controller::grpc
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;

        auto bearer(const ::grpc::CallbackServerContext& context) -> std::string
        {
            const auto& metadata = context.client_metadata();
            const auto [first, last] = metadata.equal_range("authorization");
            if (first == last || std::next(first) != last)
            {
                return {};
            }
            const std::string_view value(first->second.data(), first->second.size());
            constexpr std::string_view prefix = "Bearer ";
            if (!value.starts_with(prefix))
            {
                return {};
            }
            return std::string(value.substr(prefix.size()));
        }

        enum class Permission : std::uint8_t
        {
            query_capabilities,
        };
        auto allowed(const security::Principal& principal, Permission permission) -> bool
        {
            if (principal.id_ == data::User::invalid_id_ ||
                permission != Permission::query_capabilities)
            {
                return false;
            }
            return principal.auth_ == data::User::Auth::normal ||
                   principal.auth_ == data::User::Auth::administrator;
        }

        auto respond(agrpc::ReactorPtr<agrpc::ServerUnaryReactor> reactor,
                     transfer::v1::GetCapabilitiesResponse* response,
                     security::Authentication& authentication, std::string token, bool ready)
            -> cobalt::task<void>
        {
            ::grpc::Status status;
            try
            {
                using enum ::grpc::StatusCode;
                if (!ready)
                {
                    status = {UNAVAILABLE, "Server unavailable"};
                }
                else if (auto principal = authentication.authenticate(token); !principal)
                {
                    status = {UNAUTHENTICATED, "Authentication required"};
                }
                else if (!allowed(*principal, Permission::query_capabilities))
                {
                    status = {PERMISSION_DENIED, "Permission denied"};
                }
                else
                {
                    service::grpc::getCapabilities(*response);
                }
            }
            catch (...)
            {
                status = {::grpc::StatusCode::INTERNAL, "Could not build transfer capabilities"};
            }
            reactor->initiate_finish(std::move(status));
            co_await reactor->wait_for_finish(cobalt::use_op);
        }
    } // namespace

    TransferController::TransferController(boost::asio::any_io_executor executor,
                                           security::Authentication& authentication,
                                           netdisk::core::work::WorkManager& workers)
        : executor_(std::move(executor)), authentication_(authentication), workers_(workers)
    {
    }

    auto
    TransferController::GetCapabilities(::grpc::CallbackServerContext* context,
                                        const transfer::v1::GetCapabilitiesRequest* /*request*/,
                                        transfer::v1::GetCapabilitiesResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        auto strand = asio::make_strand(executor_);
        auto reactor = agrpc::make_reactor<agrpc::ServerUnaryReactor>(strand);
        auto* result = reactor->get();
        // Construct the Cobalt task on the application executor, off the gRPC callback thread.
        asio::post(strand,
                   [strand, operation = std::move(reactor), response, auth = &authentication_,
                    token = bearer(*context), ready = ready_.load()]() mutable -> void
                   {
                       cobalt::spawn(
                           strand,
                           respond(std::move(operation), response, *auth, std::move(token), ready),
                           asio::detached);
                   });
        return result;
    }

    void registerAll(::grpc::ServerBuilder& builder, TransferController& controller)
    {
        builder.RegisterService(&controller);
    }
} // namespace netdisk::controller::grpc
