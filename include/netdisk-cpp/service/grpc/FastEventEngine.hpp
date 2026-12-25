#pragma once

#include <cstddef>
#include <memory>

#include <grpc/event_engine/event_engine.h>

namespace netdisk::service::grpc
{
    inline constexpr std::size_t default_grpc_initial_read_bytes = 17UZ * 1024;
    inline constexpr std::size_t default_grpc_max_read_bytes = 64UZ * 1024;

    auto makeFastEventEngine(std::shared_ptr<grpc_event_engine::experimental::EventEngine> inner,
                             std::size_t initial_read_bytes = default_grpc_initial_read_bytes,
                             std::size_t max_read_bytes = default_grpc_max_read_bytes)
        -> std::shared_ptr<grpc_event_engine::experimental::EventEngine>;
} // namespace netdisk::service::grpc
