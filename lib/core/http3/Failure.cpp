#include "netdisk-cpp/core/http3/Failure.hpp"

namespace netdisk::core::http3
{
    Failure::Failure(FailureKind kind, const std::string& message, int code)
        : std::runtime_error(message), kind_(kind), code_(code)
    {
    }

    auto Failure::scope() const noexcept -> FailureScope
    {
        return kind_ == FailureKind::stream_rejected || kind_ == FailureKind::stream_reset
                   ? FailureScope::stream
                   : FailureScope::connection;
    }

    auto Failure::unavailable() const noexcept -> bool
    {
        return kind_ == FailureKind::unavailable || kind_ == FailureKind::handshake_timeout ||
               kind_ == FailureKind::connection_lost;
    }
} // namespace netdisk::core::http3
