#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt/channel.hpp>
#include <boost/cobalt/generator.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::core::http
{
    namespace detail
    {
        template <class Signature>
        struct StreamOperation
            : pro::facade_builder::add_convention<pro::operator_dispatch<"()">, Signature>::
                  template support_copy<pro::constraint_level::nontrivial>::build
        {
        };
    } // namespace detail

    // Own the adapter across suspension. A zero-length result is EOF.
    class StreamSource
    {
            using Read = detail::StreamOperation<boost::cobalt::task<std::size_t>(std::span<char>)>;
            pro::proxy<Read> reader_;

        public:
            template <class Reader>
                requires(!std::same_as<std::remove_cvref_t<Reader>, StreamSource> &&
                         std::is_invocable_r_v<boost::cobalt::task<std::size_t>, Reader&,
                                               std::span<char>>)
            StreamSource(Reader&& reader)
                : reader_(pro::make_proxy<Read>(std::forward<Reader>(reader)))
            {
            }
            auto operator()(std::span<char> output) -> boost::cobalt::task<std::size_t>
            {
                return (*reader_)(output);
            }
    };

    namespace detail
    {
        using Completion =
            boost::cobalt::completion_handler<boost::system::error_code, std::size_t>;
        using ReadAt =
            StreamOperation<void(std::uint64_t, boost::asio::mutable_buffer, Completion)>;
        auto readFile(pro::proxy_view<ReadAt> read, std::uint64_t& offset, std::span<char> output)
            -> boost::cobalt::task<std::size_t>;

        PRO_DEF_MEM_DISPATCH(MemHttpReadSome, readSome);
        PRO_DEF_MEM_DISPATCH(MemHttpDone, isDone);
        struct HttpInput : pro::facade_builder::add_convention<MemHttpReadSome, void(Completion)>::
                               add_convention<MemHttpDone, bool() const>::build
        {
        };
        auto readHttpBody(pro::proxy_view<HttpInput> input,
                          boost::beast::http::buffer_body::value_type& body, std::span<char> output)
            -> boost::cobalt::task<std::size_t>;

        PRO_DEF_MEM_DISPATCH(MemCopyChunk, copyTo);
        PRO_DEF_MEM_DISPATCH(MemNextChunk, next);
        struct ChunkReader
            : pro::facade_builder::add_convention<MemCopyChunk,
                                                  std::size_t(std::size_t, std::span<char>) const>::
                  add_convention<MemNextChunk, boost::cobalt::task<bool>()>::build
        {
        };
        auto readChunks(pro::proxy_view<ChunkReader> reader, std::size_t& offset,
                        std::span<char> output) -> boost::cobalt::task<std::size_t>;
    } // namespace detail

    template <class File> auto fromFile(File& file, std::uint64_t offset) -> StreamSource
    {
        if constexpr (
            requires(detail::Completion complete, boost::asio::mutable_buffer buffer) {
                file.async_read_some_at(offset, buffer, std::move(complete));
            } ||
            requires(detail::Completion complete, boost::asio::mutable_buffer buffer) {
                file.read_some_at(offset, buffer).initiate(std::move(complete));
            })
        {
            auto read = [&file](std::uint64_t position, boost::asio::mutable_buffer buffer,
                                detail::Completion complete)
            {
                if constexpr (requires {
                                  file.async_read_some_at(position, buffer, std::move(complete));
                              })
                {
                    file.async_read_some_at(position, buffer, std::move(complete));
                }
                else
                {
                    file.read_some_at(position, buffer).initiate(std::move(complete));
                }
            };
            return [read, offset](std::span<char> output) mutable
            {
                return detail::readFile(pro::make_proxy_view<detail::ReadAt>(read), offset, output);
            };
        }
        else
        {
            // Application file adapters may expose an awaitable without an initiation function.
            return
                [&file, offset](std::span<char> output) mutable -> boost::cobalt::task<std::size_t>
            {
                const auto buffer = boost::asio::buffer(output.data(), output.size());
                try
                {
                    std::size_t size;
                    if constexpr (requires {
                                      file.async_read_some_at(offset, buffer,
                                                              boost::cobalt::use_op);
                                  })
                    {
                        size =
                            co_await file.async_read_some_at(offset, buffer, boost::cobalt::use_op);
                    }
                    else
                    {
                        size = co_await file.read_some_at(offset, buffer);
                    }
                    offset += size;
                    co_return size;
                }
                catch (const boost::system::system_error& error)
                {
                    if (error.code() != boost::asio::error::eof)
                    {
                        throw;
                    }
                }
                co_return 0;
            };
        }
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

    template <class Chunk, class Next> auto fromChunks(Next next) -> StreamSource
    {
        class Chunks
        {
                Next next_;
                Chunk chunk_{};

            public:
                explicit Chunks(Next input) : next_(std::move(input)) {}
                auto copyTo(std::size_t offset, std::span<char> output) const -> std::size_t
                {
                    const auto remaining = std::span(chunk_.data(), chunk_.size()).subspan(offset);
                    const auto count = std::min(output.size(), remaining.size());
                    std::ranges::copy(remaining.first(count), output.begin());
                    return count;
                }
                auto next() -> boost::cobalt::task<bool>
                {
                    auto value = co_await next_();
                    if (!value)
                    {
                        co_return false;
                    }
                    chunk_ = std::move(*value);
                    co_return true;
                }
        };
        return [chunks = Chunks{std::move(next)},
                offset = std::size_t{}](std::span<char> output) mutable
        {
            return detail::readChunks(pro::make_proxy_view<detail::ChunkReader>(chunks), offset,
                                      output);
        };
    }

    auto fromChannel(boost::cobalt::channel<std::optional<std::vector<char>>>& channel)
        -> StreamSource;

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
        struct Input
        {
                Stream& stream_;
                Buffer& buffer_;
                decltype(parser) parser_;
                auto isDone() const -> bool { return parser_.is_done(); }
                void readSome(detail::Completion complete)
                {
                    boost::beast::http::async_read_some(stream_, buffer_, parser_,
                                                        std::move(complete));
                }
        };
        return [input = Input{stream, buffer, parser}](std::span<char> output) mutable
        {
            return detail::readHttpBody(pro::make_proxy_view<detail::HttpInput>(input),
                                        input.parser_.get().body(), output);
        };
    }
} // namespace netdisk::core::http
