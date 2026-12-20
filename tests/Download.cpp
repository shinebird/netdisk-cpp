#include "../lib/service/http/DownloadRange.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/core/http/detail/WriteStream.hpp"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <future>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <boost/asio/random_access_file.hpp>
#include <boost/beast/_experimental/test/stream.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/cobalt/io/random_access_file.hpp>
#include <boost/cobalt/run.hpp>

namespace
{
    namespace core = netdisk::core::http;
    namespace compression = netdisk::utils::compression;
    namespace http = boost::beast::http;
    namespace cobalt = boost::cobalt;
    namespace asio = boost::asio;
    namespace fs = std::filesystem;

    constexpr unsigned http_1_1 = 11;
    constexpr std::size_t partial_write_size = 13;

    void require(bool value, const char* description)
    {
        if (!value)
        {
            throw std::runtime_error(description);
        }
    }

    void verifyChunkBuffer()
    {
        constexpr std::string_view data = "0123456789abcdef";
        core::detail::ChunkBuffer block(data.size());
        const auto payload = block.payload();
        require(payload.size() == data.size(), "Incorrect payload capacity");
        data.copy(payload.data(), data.size());
        using boost::beast::buffers_to_string;
        const auto full = block.frame(data.size());
        constexpr std::string_view header = "10\r\n";
        require(buffers_to_string(full) == "10\r\n0123456789abcdef\r\n" &&
                    (full + header.size()).data() == payload.data(),
                "Chunk payload was copied or framed incorrectly");
        require(buffers_to_string(block.frame(1)) == "1\r\n0\r\n",
                "Short chunk retained previous data");
        require(buffers_to_string(block.frame(0)) == "0\r\n\r\n", "Missing final chunk");

        constexpr auto size = core::detail::download_block_size;
        const core::detail::WriteRemaining remaining{size};
        require(remaining({}, 0) == size &&
                    remaining({}, partial_write_size) == size - partial_write_size &&
                    remaining({}, size) == 0 &&
                    remaining(asio::error::operation_aborted, partial_write_size) == 0,
                "Incorrect completion condition for a partial write");
    }

    auto pieces(std::string_view data) -> cobalt::generator<std::string_view>
    {
        co_yield data.substr(0, 5);
        co_yield std::string_view{};
        co_return data.substr(5);
    }

    struct AwaitableFile
    {
            std::string_view data_;
            auto read_some_at(std::uint64_t offset, asio::mutable_buffer buffer)
                -> cobalt::task<std::size_t>
            {
                co_return asio::buffer_copy(buffer, asio::buffer(data_.substr(offset)));
            }
    };

    auto byteChunks() -> cobalt::generator<std::vector<unsigned char>>
    {
        co_yield std::vector<unsigned char>{'a', 'b'};
        co_return std::vector<unsigned char>{'c'};
    }

    auto receiveReply(core::StreamSource source, std::optional<std::uint64_t> length,
                      unsigned version) -> cobalt::task<std::string>
    {
        const auto executor = co_await cobalt::this_coro::executor;
        boost::beast::test::stream sender(executor), receiver(executor);
        sender.connect(receiver);
        sender.write_size(partial_write_size);
        http::response<http::empty_body> res{http::status::ok, version};
        res.keep_alive(true);
        bool started = false;
        co_await core::detail::writeStream(sender, res, source, length, started);
        require(started, "Response start was not recorded");
        http::response_parser<http::string_body> parser;
        parser.eager(true);
        boost::system::error_code error;
        const auto raw = receiver.str();
        auto consumed = parser.put(asio::buffer(raw), error);
        if (error && error != http::error::need_more)
        {
            throw boost::system::system_error(error);
        }
        if (!parser.is_done())
        {
            parser.put_eof(error);
        }
        require(!error && consumed == raw.size() && parser.is_done(), "Invalid HTTP framing");
        require(parser.chunked() == (!length && version >= http_1_1), "Incorrect chunking");
        require(parser.keep_alive() == (length.has_value() || version >= http_1_1),
                "Incorrect response connection lifetime");
        const auto parsed_length = parser.content_length();
        require(bool(parsed_length) == length.has_value() && (!length || *parsed_length == *length),
                "Incorrect length");
        co_return std::move(parser.get().body());
    }

    auto checkReply(core::StreamSource source, std::string_view expected,
                    std::optional<std::uint64_t> length, unsigned version) -> cobalt::task<void>
    {
        const auto body = co_await receiveReply(std::move(source), length, version);
        require(body == expected, "Incorrect response bytes");
    }

    auto verifyStreams(const fs::path& path, const std::string& data) -> cobalt::task<void>
    {
        constexpr auto block_size = core::detail::download_block_size;
        constexpr auto tail = 37U;
        const std::string ranged(block_size + tail, 'r');
        AwaitableFile multi_block{.data_ = ranged};
        std::size_t position = 0;
        auto read_range = [&](std::span<char> output) -> cobalt::task<std::size_t>
        {
            require(position < ranged.size() &&
                        output.size() == std::min(block_size, ranged.size() - position),
                    "Read exceeded the block or remaining range");
            const auto offset = position;
            position += output.size();
            return multi_block.read_some_at(offset, asio::buffer(output.data(), output.size()));
        };
        co_await checkReply(read_range, ranged, ranged.size(), http_1_1);
        co_await checkReply(read_range, "", 0, http_1_1);
        co_await checkReply(core::fromFile(multi_block, 0), ranged, {}, http_1_1);

        const auto executor = co_await cobalt::this_coro::executor;
        const auto utf8 = path.u8string();
        const char* name = reinterpret_cast<const char*>(utf8.c_str());
        asio::random_access_file file(executor, name, asio::file_base::read_only);
        co_await checkReply(core::fromFile(file, 3), std::string_view(data).substr(3, 10), 10, 11);
        cobalt::io::random_access_file cobalt_file(name, cobalt::io::file::read_only, executor);
        co_await checkReply(core::fromFile(cobalt_file, data.size() - 1),
                            std::string_view(data).substr(data.size() - 1), {}, 11);
        AwaitableFile adapter{.data_ = data};
        co_await checkReply(core::fromFile(adapter, 1), std::string_view(data).substr(1), {}, 11);
        auto bytes = byteChunks();
        co_await checkReply(core::fromGenerator(bytes), "abc", {}, 11);
        for (unsigned version : {10, 11})
        {
            auto generator = pieces(data);
            co_await checkReply(core::fromGenerator(generator), data, {}, version);
        }
        cobalt::channel<std::optional<std::vector<char>>> channel(3);
        co_await channel.write(std::vector<char>{'a', 'b'});
        co_await channel.write(std::nullopt);
        co_await checkReply(core::fromChannel(channel), "ab", {}, 11);
        co_await checkReply(core::fromFile(file, 0), "", 0, 11);
        boost::beast::test::stream upstream(executor);
        upstream.append(
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n");
        boost::beast::flat_buffer buffer;
        http::response_parser<http::buffer_body> parser;
        co_await checkReply(core::fromHttpBody(upstream, buffer, parser), "abc", {}, 11);
        // Exercise the same bounded worker-to-coroutine pipe used by file/download.
        netdisk::core::work::WorkManager workers(executor);
        for (const auto& profile : compression::archiveProfiles())
        {
            compression::ArchiveStream archive(
                path, profile, profile.default_level_,
                co_await workers.acquire(netdisk::core::work::WorkKind::stream_output), executor);
            const auto body = co_await receiveReply(
                [&archive](std::span<char> bytes) -> boost::cobalt::task<std::size_t>
                { return archive.read(bytes); }, {}, 11);
            compression::TemporaryDirectory temporary(fs::temp_directory_path());
            std::string_view remaining(body);
            const auto destination = temporary.location() / "extracted";
            compression::extractArchive(
                [&remaining](std::span<char> output)
                {
                    const auto count = remaining.copy(output.data(), output.size());
                    remaining.remove_prefix(count);
                    return count;
                },
                destination);
            std::ifstream input(destination / path.filename(), std::ios::binary);
            const std::string extracted{std::istreambuf_iterator<char>(input), {}};
            require(extracted == data, "Archive download failed byte comparison");
        }
        {
            const auto& profile = *compression::findProfile("tar", "");
            compression::ArchiveStream interrupted(
                path, profile, 0,
                co_await workers.acquire(netdisk::core::work::WorkKind::stream_output), executor);
            std::array<char, 32> prefix;
            require(co_await interrupted.read(prefix) > 0, "Empty archive stream");
        }
        bool rejected = false;
        try
        {
            co_await checkReply(core::fromFile(file, data.size() - 1), "", 10, 11);
        }
        catch (const std::runtime_error& e)
        {
            rejected = std::string_view(e.what()) == "Incomplete download source";
        }
        require(rejected, "Premature EOF accepted");
        rejected = false;
        try
        {
            co_await checkReply([](std::span<char> output) -> cobalt::task<std::size_t>
                                { co_return output.size() + 1; }, "", 1, http_1_1);
        }
        catch (const std::runtime_error& e)
        {
            rejected = std::string_view(e.what()) == "Incomplete download source";
        }
        require(rejected, "Oversized source result accepted");
    }
} // namespace

auto main() -> int
{
    try
    {
        verifyChunkBuffer();
        using netdisk::service::http::detail::selectRange;
        require(selectRange("bytes=0-0", 20)->count_ == 1, "Single-byte range");
        require(selectRange("bytes=-3", 20)->offset_ == 17, "Suffix range");
        require(selectRange("bytes=3-", 20)->count_ == 17, "Open range");
        require(selectRange("bytes=3-900", 20)->count_ == 17, "Clamped range");
        require(!selectRange("bytes=20-", 20) && !selectRange("bytes=0-", 0),
                "Unsatisfiable range");
        require(!selectRange("bytes=5-3", 20) && !selectRange("bytes=1-4,9-12", 20),
                "Invalid range");
        namespace url = netdisk::utils::url;
        require(url::decodeBase64("YStiJTJCYw==", true) == "a b+c", "Java + decoding");
        require(url::decodeBase64("YStiJTJCYw==") == "a+b+c", "Default + decoding");
        require(!url::decodeBase64("YQ==x") && !url::decodeBase64("YQ!Z") &&
                    !url::decodeBase64("JTI="),
                "Invalid encoding");
        compression::TemporaryDirectory temporary(fs::temp_directory_path());
        std::string data(180000, 'f');
        auto path = temporary.location() / u8"测试 +.bin";
        std::ofstream(path, std::ios::binary).write(data.data(), data.size());
        cobalt::run(verifyStreams(path, data));
        compression::CompressConfig config;
        auto pending = std::async(std::launch::async,
                                  [&] { return config.prepareDirectory(temporary.location()); });
        auto first = config.prepareDirectory(temporary.location());
        auto concurrent = pending.get();
        require(first.path() == concurrent.path(), "Duplicate cache builds");
        std::ofstream(path, std::ios::binary | std::ios::app).put('x');
        require(first.path() != config.prepareDirectory(temporary.location()).path() &&
                    fs::exists(first.path()),
                "Cache generation lifetime");
        std::cout << "PASS: URL, Range, files, channel, generator, Beast upstream, HTTP framing "
                     "for 23 streamed archives, cancellation and cache\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
