#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/service/http3/Attempt.hpp"

namespace netdisk::client
{
    auto tryHttpFallback(const ClientOptions& options, service::http3::Attempt& attempt,
                         const core::http3::Failure& failure) noexcept -> bool;
} // namespace netdisk::client
