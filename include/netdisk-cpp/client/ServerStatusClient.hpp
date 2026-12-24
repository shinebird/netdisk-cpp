#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerStatus.hpp"

#include <functional>

#include <boost/cobalt/task.hpp>

namespace netdisk::client
{
    struct StatusOptions
    {
            bool watch_{}, poll_{};
            std::uint64_t count_{};
    };
    using StatusConsumer = std::function<void(const service::runtime::ServerStatus&)>;
    auto serverStatus(const ClientOptions& options, std::string password, StatusOptions mode,
                      StatusConsumer consume) -> boost::cobalt::task<void>;
} // namespace netdisk::client
