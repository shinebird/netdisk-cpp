#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>

#include <boost/asio/write.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::core::http::detail
{
    inline constexpr std::size_t download_large_block_size = 1024UZ * 1024;

    template <class Stream>
    auto writeStream(Stream& stream,
                     boost::beast::http::response<boost::beast::http::empty_body>& res,
                     StreamSource& source, std::optional<std::uint64_t> length,
                     bool& response_started, bool large_chunked = false)
        -> boost::cobalt::task<void>
    {
        namespace http = boost::beast::http;
        const bool chunked = !length && res.version() >= 11;
        res.keep_alive(res.keep_alive() && (chunked || length.has_value()));
        if (length)
        {
            res.content_length(*length);
        }
        else if (chunked)
        {
            res.chunked(true);
        }
        http::response_serializer<http::empty_body> serializer(res);
        bool upgraded = false;
        std::size_t block_cap = download_block_size;
        if (length && *length > download_block_size)
        {
            upgraded = utils::ssl::swapTlsBuffers(stream, 0,
                                                  download_large_block_size + tls_output_overhead);
            if (upgraded)
                block_cap = download_large_block_size;
        }
        else if (!length)
        {
            const std::size_t target =
                large_chunked ? download_large_block_size : download_block_size;
            upgraded = utils::ssl::swapTlsBuffers(stream, 0, target + tls_output_overhead);
            if (upgraded)
                block_cap = target;
        }
        boost::scope::scope_exit restore_tls(
            [&]
            {
                if (upgraded && res.keep_alive())
                    (void)utils::ssl::swapTlsBuffers(stream, 0, 0);
            });
        const auto capacity = length ? std::min<std::uint64_t>(*length, block_cap) : block_cap;
        ChunkBuffer block(capacity);
        const auto payload = block.payload();
        auto remaining = length.value_or(0);
        response_started = true;
        co_await http::async_write_header(stream, serializer, boost::cobalt::use_op);
        while (!length || remaining)
        {
            const auto limit =
                length ? std::min<std::uint64_t>(remaining, payload.size()) : payload.size();
            const auto size = co_await source(payload.first(limit));
            if (size > limit || (length && !size))
            {
                throw std::runtime_error("Incomplete download source");
            }
            if (!size)
            {
                break;
            }
            const auto frame =
                chunked ? block.frame(size) : boost::asio::const_buffer(payload.data(), size);
            co_await boost::asio::async_write(stream, frame, WriteRemaining{frame.size()},
                                              boost::cobalt::use_op);
            if (length)
            {
                remaining -= size;
            }
        }
        if (chunked)
        {
            co_await boost::asio::async_write(stream, block.frame(0), boost::cobalt::use_op);
        }
    }
} // namespace netdisk::core::http::detail
