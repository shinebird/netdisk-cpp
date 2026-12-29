#pragma once

#include <cstddef>
#include <cstdint>

namespace netdisk::core::http3
{
    struct ConnectionStats
    {
            std::uint64_t pkt_sent_{0};
            std::uint64_t pkt_lost_{0};
            std::uint32_t uso_trips_{0};
            bool uso_latched_{false};
            std::size_t max_tx_udp_payload_size_{0};
            bool session_reused_{false};
    };
} // namespace netdisk::core::http3
