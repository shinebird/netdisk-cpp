#pragma once

#include <stdexcept>
#include <string>

namespace netdisk::core::http3
{
    enum class FailureKind
    {
        unavailable,
        handshake_timeout,
        certificate,
        negotiation,
        stream_rejected,
        stream_reset,
        connection_lost,
        protocol_error
    };

    enum class FailureScope
    {
        stream,
        connection
    };

    // Cancellation keeps Asio's operation_aborted. Business errors never use this type.
    class Failure final : public std::runtime_error
    {
        public:
            Failure(FailureKind kind, const std::string& message, int code = 0);
            [[nodiscard]] auto kind() const noexcept -> FailureKind { return kind_; }
            [[nodiscard]] auto scope() const noexcept -> FailureScope;
            [[nodiscard]] auto code() const noexcept -> int { return code_; }
            [[nodiscard]] auto unavailable() const noexcept -> bool;

        private:
            FailureKind kind_;
            int code_;
    };
} // namespace netdisk::core::http3
