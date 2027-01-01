#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::service::http
{
    namespace
    {
        namespace asio = boost::asio;
        namespace beast = boost::beast;
        namespace http = boost::beast::http;
        namespace fs = std::filesystem;

        // parser.put receives one contiguous flat_buffer. Its payload is borrowed until consume().
        struct BorrowedBody
        {
                using value_type = asio::const_buffer;
                class Reader
                {
                        value_type& payload_;

                    public:
                        template <bool Request, class Fields>
                        Reader(http::header<Request, Fields>& /*header*/, value_type& payload)
                            : payload_(payload)
                        {
                        }
                        static void init(const boost::optional<std::uint64_t>& /*length*/,
                                         beast::error_code& error)
                        {
                            error.clear();
                        }
                        auto put(asio::const_buffer buffer, beast::error_code& error) -> std::size_t
                        {
                            error.clear();
                            payload_ = buffer;
                            return payload_.size();
                        }
                        static void finish(beast::error_code& error) { error.clear(); }
                };
                using reader = Reader;
        };
    } // namespace

    auto uploadFile(const UploadOptions& options, http::request_parser<http::empty_body>& header,
                    core::http::SSLSocketType& stream, beast::flat_buffer& buffer,
                    core::work::WorkManager& workers, std::int64_t owner)
        -> boost::cobalt::task<std::pair<core::http::Request, bool>>
    {
        if (!header.chunked() &&
            header.content_length().value_or(std::uint64_t{0}) != options.size_)
        {
            throw boost::system::system_error(http::error::bad_content_length);
        }
        auto flow = bodyFlow(workers, owner, transfer::Direction::receive);
        header.body_limit(options.size_);
        http::request_parser<BorrowedBody> parser{std::move(header)};
        // One body view per put(), including when multiple chunks are buffered.
        parser.eager(false);
        const auto active = workers.trackTransfer();
        const auto executor = co_await boost::cobalt::this_coro::executor;
        const auto stop = workers.stopToken();
        std::optional<utils::filesystem::TemporaryUpload> temporary;
        auto open = [&]
        {
            if (utils::filesystem::reservedUploadPath(options.target_))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
            if (options.confirmed_ || !fs::is_regular_file(options.target_))
                temporary.emplace(options.target_.parent_path(), executor);
        };
        co_await core::work::run(workers, core::work::WorkKind::file, open, stop,
                                 core::work::WorkPolicy::admitted_transfer);
        // Do not hold a general worker or a permit while a slow peer supplies the body.
        std::exception_ptr failure;
        try
        {
            if (!parser.is_done() &&
                utils::string::iequalsAscii(parser.get()[http::field::expect], "100-continue"))
            {
                http::response<http::empty_body> response{http::status::continue_,
                                                          parser.get().version()};
                co_await http::async_write(stream, response, boost::cobalt::use_op);
            }

            (void)utils::ssl::swapTlsBuffers(stream, 64UZ * 1024, 0);
            std::uint64_t received = 0;
            constexpr std::size_t block_size = 64U * 1024U;
            constexpr std::size_t batch_size = 512U * 1024U;
            std::vector<char> pending;
            if (temporary && !flow.limited())
                pending.resize(
                    static_cast<std::size_t>(std::min<std::uint64_t>(options.size_, batch_size)));
            std::size_t filled = 0;
            auto flush = [&]() -> boost::cobalt::task<void>
            {
                // Request the whole remainder even when the first write is partial.
                const auto written = co_await asio::async_write(
                    temporary->file(), asio::buffer(pending.data(), filled),
                    core::http::detail::WriteRemaining{filled}, boost::cobalt::use_op);
                if (written != filled)
                    throw std::runtime_error("Incomplete file write");
                filled = 0;
            };
            bool need_more = buffer.size() == 0;
            while (!parser.is_done())
            {
                if (need_more)
                {
                    // Bound incomplete chunk metadata as well as ordinary body buffers.
                    if (buffer.size() >= block_size)
                    {
                        throw boost::system::system_error(http::error::header_limit);
                    }
                    const auto count = co_await stream.async_read_some(
                        buffer.prepare(block_size - buffer.size()), boost::cobalt::use_op);
                    buffer.commit(count);
                }
                beast::error_code error;
                const auto used = parser.put(buffer.data(), error);
                if (error && error != http::error::need_more)
                {
                    throw boost::system::system_error(error);
                }
                const auto payload = std::exchange(parser.get().body(), {});
                if (payload.size() != 0)
                {
                    if (flow.limited())
                        co_await flow.consume(payload.size(), stop);
                    if (!pending.empty())
                    {
                        auto view = payload;
                        while (view.size() != 0)
                        {
                            const auto n = asio::buffer_copy(asio::buffer(pending) + filled, view);
                            if (n == 0)
                                throw boost::system::system_error(http::error::body_limit);
                            filled += n;
                            view += n;
                            if (filled == batch_size)
                                co_await flush();
                        }
                    }
                    else if (temporary)
                    {
                        co_await asio::async_write(temporary->file(), payload,
                                                   boost::cobalt::use_op);
                    }
                    received += payload.size();
                }
                buffer.consume(used);
                need_more = buffer.size() == 0 || error == http::error::need_more;
            }
            if (received != options.size_)
            {
                throw boost::system::system_error(http::error::bad_content_length);
            }
            // A short tail, including a whole small file, needs a valid end of message.
            if (filled != 0)
                co_await flush();
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        bool stored = false;
        if (temporary)
        {
            auto finish = [&]
            {
                // The local owns cleanup even if publishing fails.
                const boost::scope::scope_exit cleanup([&] { temporary.reset(); });
                if (!failure && !stop.stop_requested())
                    stored = temporary->publish(options.target_, options.confirmed_);
            };
            co_await core::work::run(workers, core::work::WorkKind::file, finish, {},
                                     core::work::WorkPolicy::admitted_transfer);
        }
        if (failure)
            std::rethrow_exception(failure);
        if (stop.stop_requested())
            throw core::work::WorkException(core::work::WorkError::cancelled);
        co_return std::pair{pro::make_proxy<core::http::proxy::Request>(std::move(parser.get())),
                            stored};
    }
} // namespace netdisk::service::http
