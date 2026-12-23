#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"

namespace netdisk::service::integrity
{
    enum class Action
    {
        capabilities,
        open,
        run,
        scan,
        digests,
        status,
        cancel
    };
    struct Call
    {
            Action action_;
            std::string id_;
            const Request* request_{};
            const Partner* partner_{};
            std::string root_;
            const Selection* select_{};
            const Sink* receive_{};
            Progress progress_;
            Report report_;
    };
    struct Endpoint
    {
            const client::ClientOptions& options_;
            const std::string& token_;
            work::WorkManager& workers_;
            std::int64_t owner_{};
            auto charge(bool send, std::size_t bytes) const -> cobalt::task<void>;
    };
    using Exchange = cobalt::task<void>(const Endpoint&, Call&);
} // namespace netdisk::service::integrity
namespace netdisk::service::http
{
    integrity::Exchange integrityExchange;
}
namespace netdisk::service::grpc
{
    integrity::Exchange integrityExchange;
}
