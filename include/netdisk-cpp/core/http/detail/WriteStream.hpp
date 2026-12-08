#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"

#include <stdexcept>

#include <boost/asio/write.hpp>

namespace netdisk::core::http::detail
{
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
        std::vector<char> block(64 * 1024);
        auto remaining = length.value_or(0);
        response_started = true;
        co_await http::async_write_header(stream, serializer, boost::cobalt::use_op);
        while (!length || remaining)
        {
            const auto limit =
                length ? std::min<std::uint64_t>(remaining, block.size()) : block.size();
            const auto size = co_await source(std::span(block).first(limit));
            if (size > limit || (length && !size))
            {
                throw std::runtime_error("Incomplete download source");
            }
            if (!size)
            {
                break;
            }
            auto bytes = boost::asio::buffer(block.data(), size);
            if (chunked)
            {
                co_await boost::asio::async_write(stream, http::make_chunk(bytes),
                                                  boost::cobalt::use_op);
            }
            else
            {
                co_await boost::asio::async_write(stream, bytes, boost::cobalt::use_op);
            }
            if (length)
            {
                remaining -= size;
            }
        }
        if (chunked)
        {
            co_await boost::asio::async_write(stream, http::make_chunk_last(),
                                              boost::cobalt::use_op);
        }
    }
} // namespace netdisk::core::http::detail
