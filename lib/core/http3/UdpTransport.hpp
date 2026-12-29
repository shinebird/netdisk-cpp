#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <mswsock.h>
    #include <timeapi.h>
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #ifndef UDP_SEND_MSG_SIZE
        #define UDP_SEND_MSG_SIZE 2
    #endif
#else
    #include <cerrno>
    #include <sys/socket.h>
#endif

#include <boost/asio/ip/udp.hpp>

#ifndef NGHTTP3_NO_SSIZE_T
    #define NGHTTP3_NO_SSIZE_T
#endif
#include <nghttp3/nghttp3.h>

#include <ngtcp2/ngtcp2.h>

namespace netdisk::core::http3::detail
{
    inline constexpr std::size_t max_udp_datagram = 65536UZ;
    inline constexpr std::size_t uso_max_datagram = 65507UZ;
    inline constexpr std::size_t default_max_udp_payload = 1452UZ;
    inline constexpr std::size_t max_allowed_udp_payload = 16384UZ;
    inline constexpr std::size_t recv_batch_size = 256UZ;
    inline constexpr std::size_t quic_ack_thresh = 32UZ;
    inline constexpr ngtcp2_duration quic_max_ack_delay_ns = 10ULL * NGTCP2_MILLISECONDS;
    inline constexpr ngtcp2_duration loopback_initial_rtt_ns = 50ULL * NGTCP2_MILLISECONDS;
    inline constexpr std::size_t max_pacing_burst_bytes = 1024UZ * 1024UZ;
    inline constexpr std::uint64_t uso_min_acked_bytes = 65536ULL;

    inline auto computePacingBurstCap(const ngtcp2_conn_info& ci, std::size_t quantum) noexcept
        -> std::size_t
    {
        if (ci.smoothed_rtt == 0ULL || ci.cwnd == 0ULL)
            return quantum;
        // Align pacing bursts with ~1 ms OS timer granularity on high-bandwidth links;
        // lower-rate/congested paths naturally fall back to ngtcp2's send_quantum.
        const std::uint64_t one_ms =
            ci.smoothed_rtt <= NGTCP2_MILLISECONDS
                ? ci.cwnd
                : (ci.cwnd / std::max<std::uint64_t>(1ULL, ci.smoothed_rtt / NGTCP2_MILLISECONDS));
        return std::max(quantum, static_cast<std::size_t>(std::min<std::uint64_t>(
                                     one_ms, static_cast<std::uint64_t>(max_pacing_burst_bytes))));
    }
    inline constexpr std::uint64_t conn_rx_window = 32ULL * 1024ULL * 1024ULL;
    inline constexpr std::uint64_t bidi_stream_rx_window = 16ULL * 1024ULL * 1024ULL;
    inline constexpr std::uint64_t uni_stream_rx_window = 256ULL * 1024ULL;
    inline constexpr std::uint64_t max_concurrent_bidi_streams = 100ULL;

    inline auto isLoopbackSockAddr(const sockaddr_storage& ss) noexcept -> bool
    {
        if (ss.ss_family == AF_INET)
        {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(&ss);
            const auto addr = ntohl(sin->sin_addr.s_addr);
            return (addr >> 24) == 127UL;
        }
        if (ss.ss_family == AF_INET6)
        {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
            if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr))
                return true;
            if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr))
            {
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(&sin6->sin6_addr);
                return bytes[12] == 127U;
            }
        }
        return false;
    }

    // Scopes Windows 1 ms multimedia timer resolution to active HTTP/3 endpoints so
    // short delayed-ACK and pacing waits do not oversleep to the 15.625 ms default tick.
    class HighResTimerGuard
    {
        public:
            HighResTimerGuard() noexcept
            {
#ifdef _WIN32
                std::lock_guard lock(mu_);
                if (ref_count_ == 0UZ)
                    (void)::timeBeginPeriod(1U);
                ++ref_count_;
                active_ = true;
#endif
            }

            ~HighResTimerGuard() noexcept { release(); }

            HighResTimerGuard(const HighResTimerGuard&) = delete;
            auto operator=(const HighResTimerGuard&) -> HighResTimerGuard& = delete;

            HighResTimerGuard(HighResTimerGuard&& other) noexcept : active_(other.active_)
            {
                other.active_ = false;
            }

            auto operator=(HighResTimerGuard&& other) noexcept -> HighResTimerGuard&
            {
                if (this != &other)
                {
                    release();
                    active_ = other.active_;
                    other.active_ = false;
                }
                return *this;
            }

        private:
            void release() noexcept
            {
#ifdef _WIN32
                if (!active_)
                    return;
                std::lock_guard lock(mu_);
                if (ref_count_ > 0UZ && --ref_count_ == 0UZ)
                    (void)::timeEndPeriod(1U);
                active_ = false;
#endif
            }

#ifdef _WIN32
            static inline std::mutex mu_;
            static inline std::size_t ref_count_{0};
#endif
            bool active_{false};
    };

    enum class UsoMode : std::uint8_t
    {
        automatic,
        on,
        off,
    };

    inline auto parseUsoMode(std::string_view text) noexcept -> UsoMode
    {
        if (text == "off")
            return UsoMode::off;
        if (text == "on")
            return UsoMode::on;
        return UsoMode::automatic;
    }

    inline auto effectiveUsoMode(UsoMode mode, std::size_t max_udp_payload) noexcept -> UsoMode
    {
        // On jumbo loopback payloads (> 1452 B), 3x16 KiB Windows USO batches drop packets
        // before latching off; "auto" skips USO unless explicitly forced with "on".
        if (mode == UsoMode::automatic && max_udp_payload > default_max_udp_payload)
            return UsoMode::off;
        return mode;
    }

    inline auto nowNs() noexcept -> ngtcp2_tstamp
    {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
        return static_cast<ngtcp2_tstamp>(std::max<std::int64_t>(0, ns.count()));
    }

    inline auto setSocketBuffers(boost::asio::ip::udp::socket& sock, int rx_bytes,
                                 int tx_bytes) noexcept -> void
    {
        boost::system::error_code ec;
        (void)sock.set_option(boost::asio::socket_base::receive_buffer_size(rx_bytes), ec);
        ec.clear();
        (void)sock.set_option(boost::asio::socket_base::send_buffer_size(tx_bytes), ec);
    }

    // Per-connection UDP Segmentation Offload backoff + latch state.
    // On Windows loopback, 3x16 KiB USO batches can be silently dropped by the kernel;
    // latching fallback to sendto() after >= 2 loss trips eliminates repeating PTO loops.
    struct UsoState
    {
            std::uint64_t lost_seen_{0};
            std::uint32_t trips_{0};
            std::size_t cur_cwnd_{0};
            bool backoff_{false};
            bool latched_{false};

            void observe(std::uint64_t pkt_lost, std::size_t cwnd, bool enable_latch) noexcept
            {
                cur_cwnd_ = cwnd;
                if (pkt_lost > lost_seen_)
                {
                    lost_seen_ = pkt_lost;
                    ++trips_;
                    backoff_ = true;
                    if (enable_latch && trips_ >= 2U)
                        latched_ = true;
                }
                else if (backoff_ && !latched_ && cwnd > 1024UZ * 1024UZ)
                {
                    backoff_ = false;
                }
            }

            [[nodiscard]] auto canUse(bool uso_available, std::size_t cnt, std::size_t min_cnt,
                                      std::size_t max_cnt, std::size_t bytes,
                                      std::uint64_t acked_bytes) const noexcept -> bool
            {
                return uso_available && !backoff_ && !latched_ && cnt >= min_cnt &&
                       cnt <= max_cnt && bytes <= uso_max_datagram &&
                       acked_bytes > uso_min_acked_bytes;
            }
    };

    enum class SendResult : std::uint8_t
    {
        sent,
        would_block,
        error,
    };

    class UdpSender
    {
        public:
            void init(boost::asio::ip::udp::socket& sock, UsoMode mode) noexcept
            {
                uso_available_ = false;
                if (mode == UsoMode::off)
                    return;
#ifdef _WIN32
                GUID sendmsg_guid = WSAID_WSASENDMSG;
                DWORD bytes = 0;
                const auto fd = sock.native_handle();
                if (::WSAIoctl(fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &sendmsg_guid,
                               sizeof(sendmsg_guid), &wsa_send_msg_, sizeof(wsa_send_msg_), &bytes,
                               nullptr, nullptr) == 0 &&
                    wsa_send_msg_ != nullptr)
                {
                    uso_available_ = true;
                }
#else
                (void)sock;
#endif
            }

            [[nodiscard]] auto usoAvailable() const noexcept -> bool { return uso_available_; }

            [[nodiscard]] auto sendBatch(boost::asio::ip::udp::socket& sock,
                                         const sockaddr* remote_addr, int remote_len,
                                         const std::byte* data, std::size_t total_len,
                                         std::size_t seg_size, bool use_uso,
                                         std::size_t& sent_offset) noexcept -> SendResult
            {
                sent_offset = 0UZ;
                if (total_len == 0UZ)
                    return SendResult::sent;
                const auto fd = sock.native_handle();
#ifdef _WIN32
                if (use_uso && uso_available_ && wsa_send_msg_)
                {
                    alignas(WSACMSGHDR) char cmsg_buf[WSA_CMSG_SPACE(sizeof(DWORD))]{};
                    WSABUF wbuf{};
                    wbuf.buf = const_cast<CHAR*>(reinterpret_cast<const CHAR*>(data));
                    wbuf.len = static_cast<ULONG>(total_len);
                    WSAMSG msg{};
                    msg.name = const_cast<LPSOCKADDR>(remote_addr);
                    msg.namelen = remote_addr ? remote_len : 0;
                    msg.lpBuffers = &wbuf;
                    msg.dwBufferCount = 1;
                    msg.Control.buf = cmsg_buf;
                    msg.Control.len = sizeof(cmsg_buf);
                    auto* cmsg = WSA_CMSG_FIRSTHDR(&msg);
                    cmsg->cmsg_level = IPPROTO_UDP;
                    cmsg->cmsg_type = UDP_SEND_MSG_SIZE;
                    cmsg->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
                    const auto seg_dw = static_cast<DWORD>(seg_size);
                    std::memcpy(WSA_CMSG_DATA(cmsg), &seg_dw, sizeof(seg_dw));
                    DWORD bytes_sent = 0;
                    if (wsa_send_msg_(fd, &msg, 0, &bytes_sent, nullptr, nullptr) == 0)
                    {
                        sent_offset = total_len;
                        return SendResult::sent;
                    }
                    const int err = ::WSAGetLastError();
                    if (err == WSAEWOULDBLOCK)
                        return SendResult::would_block;
                    // Runtime USO failure (unsupported NIC/path); permanently disable.
                    uso_available_ = false;
                }
                while (sent_offset < total_len)
                {
                    const std::size_t chunk = std::min(seg_size, total_len - sent_offset);
                    const auto* ptr = reinterpret_cast<const char*>(data + sent_offset);
                    const int rc = remote_addr ? ::sendto(fd, ptr, static_cast<int>(chunk), 0,
                                                          remote_addr, remote_len)
                                               : ::send(fd, ptr, static_cast<int>(chunk), 0);
                    if (rc >= 0)
                    {
                        sent_offset += chunk;
                        continue;
                    }
                    const int err = ::WSAGetLastError();
                    if (err == WSAEMSGSIZE)
                    {
                        sent_offset += chunk;
                        continue;
                    }
                    if (err == WSAEWOULDBLOCK)
                        return SendResult::would_block;
                    return SendResult::error;
                }
                return SendResult::sent;
#else
                (void)use_uso;
                while (sent_offset < total_len)
                {
                    const std::size_t chunk = std::min(seg_size, total_len - sent_offset);
                    const ssize_t rc = remote_addr
                                           ? ::sendto(fd, data + sent_offset, chunk, 0, remote_addr,
                                                      static_cast<socklen_t>(remote_len))
                                           : ::send(fd, data + sent_offset, chunk, 0);
                    if (rc >= 0)
                    {
                        sent_offset += chunk;
                        continue;
                    }
                    if (errno == EMSGSIZE)
                    {
                        sent_offset += chunk;
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                        return SendResult::would_block;
                    return SendResult::error;
                }
                return SendResult::sent;
#endif
            }

            [[nodiscard]] static auto recvFromNonBlocking(boost::asio::ip::udp::socket& sock,
                                                          std::byte* dst, std::size_t cap,
                                                          sockaddr_storage& remote,
                                                          int& remote_len) noexcept -> std::size_t
            {
                const auto fd = sock.native_handle();
#ifdef _WIN32
                remote_len = sizeof(remote);
                const int rc = ::recvfrom(fd, reinterpret_cast<char*>(dst), static_cast<int>(cap),
                                          0, reinterpret_cast<sockaddr*>(&remote), &remote_len);
                return rc > 0 ? static_cast<std::size_t>(rc) : 0UZ;
#else
                socklen_t slen = sizeof(remote);
                const ssize_t rc =
                    ::recvfrom(fd, dst, cap, 0, reinterpret_cast<sockaddr*>(&remote), &slen);
                if (rc > 0)
                {
                    remote_len = static_cast<int>(slen);
                    return static_cast<std::size_t>(rc);
                }
                return 0UZ;
#endif
            }

            [[nodiscard]] static auto recvConnectedNonBlocking(boost::asio::ip::udp::socket& sock,
                                                               std::byte* dst,
                                                               std::size_t cap) noexcept
                -> std::size_t
            {
                const auto fd = sock.native_handle();
#ifdef _WIN32
                const int rc = ::recv(fd, reinterpret_cast<char*>(dst), static_cast<int>(cap), 0);
                return rc > 0 ? static_cast<std::size_t>(rc) : 0UZ;
#else
                const ssize_t rc = ::recv(fd, dst, cap, 0);
                return rc > 0 ? static_cast<std::size_t>(rc) : 0UZ;
#endif
            }

            [[nodiscard]] static auto sendConnectedNonBlocking(boost::asio::ip::udp::socket& sock,
                                                               const std::byte* data,
                                                               std::size_t len) noexcept
                -> SendResult
            {
                const auto fd = sock.native_handle();
#ifdef _WIN32
                const int rc =
                    ::send(fd, reinterpret_cast<const char*>(data), static_cast<int>(len), 0);
                if (rc >= 0)
                    return SendResult::sent;
                const int err = ::WSAGetLastError();
                if (err == WSAEMSGSIZE)
                    return SendResult::sent;
                return err == WSAEWOULDBLOCK ? SendResult::would_block : SendResult::error;
#else
                const ssize_t rc = ::send(fd, data, len, 0);
                if (rc >= 0)
                    return SendResult::sent;
                if (errno == EMSGSIZE)
                    return SendResult::sent;
                return (errno == EAGAIN || errno == EWOULDBLOCK) ? SendResult::would_block
                                                                 : SendResult::error;
#endif
            }

        private:
#ifdef _WIN32
            LPFN_WSASENDMSG wsa_send_msg_{nullptr};
#endif
            bool uso_available_{false};
    };

    struct CidKey
    {
            std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> data{};
            std::size_t len{0};

            auto operator==(const CidKey& other) const noexcept -> bool
            {
                return len == other.len && std::memcmp(data.data(), other.data.data(), len) == 0;
            }
    };

    struct CidKeyHash
    {
            auto operator()(const CidKey& key) const noexcept -> std::size_t
            {
                std::uint64_t h = 14695981039346656037ULL;
                for (std::size_t i = 0; i < key.len; ++i)
                {
                    h ^= key.data[i];
                    h *= 1099511628211ULL;
                }
                return static_cast<std::size_t>(h ^ (key.len * 0x9e3779b97f4a7c15ULL));
            }
    };

    inline auto makeCidKey(const std::uint8_t* ptr, std::size_t len) noexcept -> CidKey
    {
        CidKey k{};
        k.len = std::min<std::size_t>(len, k.data.size());
        if (k.len > 0UZ)
            std::memcpy(k.data.data(), ptr, k.len);
        return k;
    }

    inline auto makeNv(std::string_view key, std::string_view val) noexcept -> nghttp3_nv
    {
        return nghttp3_nv{
            const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(key.data())),
            const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(val.data())),
            key.size(),
            val.size(),
            NGHTTP3_NV_FLAG_NONE,
        };
    }
} // namespace netdisk::core::http3::detail
