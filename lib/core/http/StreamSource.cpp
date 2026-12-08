#include "netdisk-cpp/core/http/StreamSource.hpp"

namespace netdisk::core::http
{
    namespace detail
    {
        // Drive the concrete I/O through Cobalt's completion handler without a second coroutine.
        auto readFile(pro::proxy_view<ReadAt> read, std::uint64_t& offset, std::span<char> output)
            -> boost::cobalt::task<std::size_t>
        {
            auto operation =
                boost::asio::async_initiate<decltype(boost::cobalt::use_op),
                                            void(boost::system::error_code, std::size_t)>(
                    [&](auto complete)
                    {
                        (*read)(offset, boost::asio::buffer(output.data(), output.size()),
                                std::move(complete));
                    },
                    boost::cobalt::use_op);
            auto [error, size] = co_await boost::cobalt::as_tuple(operation);
            if (error && error != boost::asio::error::eof)
            {
                throw boost::system::system_error(error);
            }
            offset += size;
            co_return size;
        }

        auto readChunks(pro::proxy_view<ChunkReader> reader, std::size_t& offset,
                        std::span<char> output) -> boost::cobalt::task<std::size_t>
        {
            while (!output.empty())
            {
                const auto count = reader->copyTo(offset, output);
                if (count != 0)
                {
                    offset += count;
                    co_return count;
                }
                if (!co_await reader->next())
                {
                    break;
                }
                offset = 0;
            }
            co_return 0;
        }

        auto readHttpBody(pro::proxy_view<HttpInput> input,
                          boost::beast::http::buffer_body::value_type& body, std::span<char> output)
            -> boost::cobalt::task<std::size_t>
        {
            body.data = output.data();
            body.size = output.size();
            while (!input->isDone() && body.size == output.size())
            {
                auto operation =
                    boost::asio::async_initiate<decltype(boost::cobalt::use_op),
                                                void(boost::system::error_code, std::size_t)>(
                        [&](auto complete) { input->readSome(std::move(complete)); },
                        boost::cobalt::use_op);
                auto [error, consumed] = co_await boost::cobalt::as_tuple(operation);
                if (error && error != boost::beast::http::error::need_buffer)
                {
                    throw boost::system::system_error(error);
                }
            }
            co_return output.size() - body.size;
        }
    } // namespace detail

    auto fromChannel(boost::cobalt::channel<std::optional<std::vector<char>>>& channel)
        -> StreamSource
    {
        return fromChunks<std::vector<char>>([&channel] { return channel.read(); });
    }
} // namespace netdisk::core::http
