#pragma once

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/beast/http/chunk_encode.hpp>
#include <boost/system/error_code.hpp>

namespace netdisk::core::http::detail
{
    inline constexpr std::size_t download_block_size = 256UZ * 1024;
    // Leave space for HTTP framing and the TLS records of one data block.
    inline constexpr std::size_t tls_output_overhead = 4UZ * 1024;

    // Let Asio offer the entire remainder instead of limiting each write to 64 KiB.
    class WriteRemaining
    {
        public:
            explicit WriteRemaining(std::size_t total) : total_(total) {}

            auto operator()(const boost::system::error_code& error, std::size_t written) const
                -> std::size_t
            {
                return error ? 0 : total_ - written;
            }

        private:
            std::size_t total_;
    };

    // Read directly into the payload. Both views borrow storage until the write completes.
    class ChunkBuffer
    {
        public:
            explicit ChunkBuffer(std::size_t capacity) : storage_(prefix_ + capacity + 2) {}

            auto payload() -> std::span<char>
            {
                return std::span(storage_).subspan(prefix_, storage_.size() - prefix_ - 2);
            }

            auto frame(std::size_t size) -> boost::asio::const_buffer
            {
                namespace asio = boost::asio;
                if (size == 0)
                {
                    static constexpr std::string_view last_chunk = "0\r\n\r\n";
                    return asio::buffer(last_chunk);
                }
                const boost::beast::http::chunk_header header(size);
                const auto length = asio::buffer_size(header);
                auto* first = &storage_.at(prefix_ - length);
                asio::buffer_copy(asio::buffer(first, length), header);
                storage_.at(prefix_ + size) = '\r';
                storage_.at(prefix_ + size + 1) = '\n';
                return {first, length + size + 2};
            }

        private:
            static constexpr std::size_t prefix_ = (2 * sizeof(std::size_t)) + 2;
            std::vector<char> storage_;
    };
} // namespace netdisk::core::http::detail
