#include "Http3Policy.hpp"

namespace netdisk::client
{
    auto tryHttpFallback(const ClientOptions& options, service::http3::Attempt& attempt,
                         const core::http3::Failure& failure) noexcept -> bool
    {
        if (options.protocol_ != Protocol::http3_auto || options.stop_.stop_requested() ||
            attempt.fallback_used_ || attempt.local_effect_ || attempt.write_submitted_ ||
            attempt.response_started_ || !failure.unavailable())
            return false;
        attempt.fallback_used_ = true;
        return true;
    }
} // namespace netdisk::client
