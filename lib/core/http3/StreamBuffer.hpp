#pragma once

#include "netdisk-cpp/core/http3/DataSignal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#ifndef NGHTTP3_NO_SSIZE_T
    #define NGHTTP3_NO_SSIZE_T
#endif
#include <nghttp3/nghttp3.h>

namespace netdisk::core::http3::detail
{
    // ACK-safe bounded circular buffer backing a server-side nghttp3_data_reader.
    // Bytes stay immutable until nghttp3's acked_stream_data callback advances ack_pos_,
    // guaranteeing valid pointers across QUIC retransmissions with bounded per-stream RAM.
    class StreamSendRing
    {
        public:
            static constexpr std::size_t default_capacity = 4UZ * 1024UZ * 1024UZ;

            explicit StreamSendRing(std::size_t capacity = default_capacity) : buf_(capacity) {}

            [[nodiscard]] auto capacity() const noexcept -> std::size_t { return buf_.size(); }
            [[nodiscard]] auto bufferedBytes() const noexcept -> std::size_t
            {
                return write_pos_ - ack_pos_;
            }
            [[nodiscard]] auto unsentBytes() const noexcept -> std::size_t
            {
                return write_pos_ - read_pos_;
            }
            [[nodiscard]] auto writableBytes() const noexcept -> std::size_t
            {
                return buf_.size() - bufferedBytes();
            }
            [[nodiscard]] auto eof() const noexcept -> bool { return eof_; }
            [[nodiscard]] auto closed() const noexcept -> bool { return closed_; }

            [[nodiscard]] auto writeSpan() noexcept -> std::span<std::byte>
            {
                const std::size_t free_bytes = writableBytes();
                if (free_bytes == 0UZ)
                    return {};
                const std::size_t tail = write_pos_ % buf_.size();
                const std::size_t contig = std::min(free_bytes, buf_.size() - tail);
                return std::span(buf_.data() + tail, contig);
            }

            void commitWrite(std::size_t n, bool eof) noexcept
            {
                write_pos_ += n;
                if (eof)
                    eof_ = true;
            }

            void markEof() noexcept { eof_ = true; }

            // Hands up to 2 contiguous slices to nghttp3_data_reader::read_data and immediately
            // advances read_pos_ so repeated read_data calls never re-emit bytes.
            // ack_pos_ only advances in acknowledge() after peer ACK, keeping memory valid for
            // QUIC retransmissions.
            [[nodiscard]] auto takeReadable(std::array<nghttp3_vec, 2>& out) noexcept
                -> std::pair<std::size_t, bool>
            {
                const std::size_t avail = write_pos_ - read_pos_;
                if (avail == 0UZ)
                    return {0UZ, eof_};
                const std::size_t cap = buf_.size();
                const std::size_t off = read_pos_ % cap;
                const std::size_t first = std::min(avail, cap - off);
                out[0].base = reinterpret_cast<std::uint8_t*>(buf_.data() + off);
                out[0].len = first;
                if (first < avail)
                {
                    out[1].base = reinterpret_cast<std::uint8_t*>(buf_.data());
                    out[1].len = avail - first;
                    read_pos_ = write_pos_;
                    return {2UZ, eof_};
                }
                read_pos_ = write_pos_;
                return {1UZ, eof_};
            }

            // Called from nghttp3's acked_stream_data callback (DATA payload bytes only).
            void acknowledge(std::size_t n, std::vector<DataCompletion>& wake) noexcept
            {
                ack_pos_ = std::min(read_pos_, ack_pos_ + n);
                const std::size_t threshold = std::max<std::size_t>(1UZ, buf_.size() / 4UZ);
                if (writableBytes() >= threshold)
                    producer_signal_.notifyDeferred(wake);
            }

            void markClosed(std::vector<DataCompletion>& wake) noexcept
            {
                closed_ = true;
                producer_signal_.notifyDeferred(wake);
            }

            DataSignal producer_signal_;

        private:
            std::vector<std::byte> buf_;
            std::size_t ack_pos_{0};
            std::size_t read_pos_{0};
            std::size_t write_pos_{0};
            bool eof_{false};
            bool closed_{false};
    };
} // namespace netdisk::core::http3::detail
