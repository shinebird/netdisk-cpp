#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt/channel.hpp>
#include <boost/cobalt/generator.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::core::http
{
    // A zero-length result is EOF. The reply owns the destination buffer.
    using StreamSource = std::function<boost::cobalt::task<std::size_t>(std::span<char>)>;

    template <class File> auto fromFile(File& file, std::uint64_t offset) -> StreamSource
    {
        return [&file, offset](std::span<char> output) mutable -> boost::cobalt::task<std::size_t>
        {
            auto buffer = boost::asio::buffer(output.data(), output.size());
            std::size_t size;
            try
            {
                if constexpr (requires {
                                  file.async_read_some_at(offset, buffer, boost::cobalt::use_op);
                              })
                {
                    size = co_await file.async_read_some_at(offset, buffer, boost::cobalt::use_op);
                }
                else
                {
                    size = co_await file.read_some_at(offset, buffer);
                }
            }
            catch (const boost::system::system_error& error)
            {
                if (error.code() == boost::asio::error::eof)
                {
                    co_return 0;
                }
                throw;
            }
            offset += size;
            co_return size;
        };
    }

    template <class Stream> auto fromStream(Stream& stream) -> StreamSource
    {
        return [&stream](std::span<char> output) -> boost::cobalt::task<std::size_t>
        {
            auto [error, size] =
                co_await stream.async_read_some(boost::asio::buffer(output.data(), output.size()),
                                                boost::asio::as_tuple(boost::cobalt::use_op));
            if (error && error != boost::asio::error::eof)
            {
                throw boost::system::system_error(error);
            }
            co_return size;
        };
    }

    // The next chunk is pulled only after the previous one has been completely consumed.
    template <class Chunk, class Next> auto fromChunks(Next next) -> StreamSource
    {
        return [next = std::move(next), chunk = Chunk{}, offset = std::size_t{}](
                   std::span<char> output) mutable -> boost::cobalt::task<std::size_t>
        {
            while (offset == chunk.size())
            {
                auto value = co_await next();
                if (!value)
                {
                    co_return 0;
                }
                chunk = std::move(*value);
                offset = 0;
            }
            const auto count = std::min(output.size(), chunk.size() - offset);
            std::copy_n(chunk.data() + offset, count, output.data());
            offset += count;
            co_return count;
        };
    }

    inline auto fromChannel(boost::cobalt::channel<std::optional<std::vector<char>>>& channel)
        -> StreamSource
    {
        return fromChunks<std::vector<char>>([&channel] { return channel.read(); });
    }

    template <class Chunk>
    auto fromGenerator(boost::cobalt::generator<Chunk>& generator) -> StreamSource
    {
        return fromChunks<Chunk>(
            [&generator]() -> boost::cobalt::task<std::optional<Chunk>>
            {
                if (!generator)
                {
                    co_return std::nullopt;
                }
                co_return co_await generator;
            });
    }

    template <class Stream, class Buffer, bool Request>
    auto fromHttpBody(Stream& stream, Buffer& buffer,
                      boost::beast::http::parser<Request, boost::beast::http::buffer_body>& parser)
        -> StreamSource
    {
        return
            [&stream, &buffer, &parser](std::span<char> output) -> boost::cobalt::task<std::size_t>
        {
            auto& body = parser.get().body();
            body.data = output.data();
            body.size = output.size();
            while (!parser.is_done() && body.size == output.size())
            {
                auto [error, consumed] = co_await boost::beast::http::async_read_some(
                    stream, buffer, parser, boost::asio::as_tuple(boost::cobalt::use_op));
                if (error && error != boost::beast::http::error::need_buffer)
                {
                    throw boost::system::system_error(error);
                }
            }
            co_return output.size() - body.size;
        };
    }
} // namespace netdisk::core::http
