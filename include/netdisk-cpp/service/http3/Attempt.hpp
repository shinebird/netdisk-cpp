#pragma once

namespace netdisk::service::http3
{
    // One logical operation, including its in-protocol retries. Never roll this state back.
    struct Attempt
    {
            bool write_submitted_{};
            bool response_started_{};
            bool local_effect_{};
            bool fallback_used_{};
    };
} // namespace netdisk::service::http3
