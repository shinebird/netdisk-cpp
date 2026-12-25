#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>

#include <boost/asio/write.hpp>
#include <boost/scope/scope_exit.hpp>

#include <openssl/bio.h>
#include <openssl/ssl.h>

namespace netdisk::core::http::detail
{
    inline constexpr std::size_t download_large_block_size = 1024UZ * 1024;

    template <class Stream> auto swapTlsOutputBuffer(Stream& stream, std::size_t new_size) -> bool
    {
        auto* handle = stream.native_handle();
        if (!handle || ::SSL_pending(handle) != 0 || BIO_pending(::SSL_get_rbio(handle)) != 0 ||
            BIO_pending(::SSL_get_wbio(handle)) != 0)
            return false;
        void* app = SSL_get_app_data(handle);
        SSL_set_app_data(handle, nullptr);
        ::SSL_up_ref(handle);
        if (new_size > 0)
            ::SSL_clear_mode(handle, SSL_MODE_ENABLE_PARTIAL_WRITE);
        else
            ::SSL_set_mode(handle, SSL_MODE_ENABLE_PARTIAL_WRITE);
        auto next = Stream(std::move(stream.next_layer()), handle, 0, new_size);
        SSL_set_app_data(handle, app);
        stream = std::move(next);
        return true;
    }

    template <class Stream>
    auto writeStream(Stream& stream,
                     boost::beast::http::response<boost::beast::http::empty_body>& res,
                     StreamSource& source, std::optional<std::uint64_t> length,
                     bool& response_started) -> boost::cobalt::task<void>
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
        if (length && *length > download_block_size)
            upgraded = swapTlsOutputBuffer(stream, download_large_block_size + tls_output_overhead);
        boost::scope::scope_exit restore_tls(
            [&]
            {
                if (upgraded && res.keep_alive())
                    (void)swapTlsOutputBuffer(stream, 0);
            });
        const std::size_t block_cap = upgraded ? download_large_block_size : download_block_size;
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
