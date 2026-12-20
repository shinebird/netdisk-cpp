#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"

#include <bit>
#include <optional>
#include <system_error>

#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#ifdef _WIN32
    #include <windows.h>
#endif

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

        class TemporaryUpload
        {
                fs::path path_;
                asio::stream_file file_;

            public:
                TemporaryUpload(const fs::path& directory, const boost::cobalt::executor& executor)
                    : file_(executor)
                {
                    fs::create_directories(directory);
                    boost::system::error_code error;
                    for (;;)
                    {
                        path_ = directory /
                                (boost::uuids::to_string(boost::uuids::random_generator()()) +
                                 ".upload");
                        const auto utf8 = path_.u8string();
                        static_cast<void>(file_.open(std::bit_cast<const char*>(utf8.c_str()),
                                                     asio::file_base::write_only |
                                                         asio::file_base::create |
                                                         asio::file_base::exclusive,
                                                     error));
                        if (error != boost::system::errc::file_exists)
                        {
                            break;
                        }
                    }
                    if (error)
                    {
                        throw boost::system::system_error(error);
                    }
                }
                TemporaryUpload(const TemporaryUpload&) = delete;
                auto operator=(const TemporaryUpload&) -> TemporaryUpload& = delete;
                TemporaryUpload(TemporaryUpload&&) = delete;
                auto operator=(TemporaryUpload&&) -> TemporaryUpload& = delete;
                ~TemporaryUpload()
                {
                    if (!path_.empty())
                    {
                        boost::system::error_code close_error;
                        if (file_.is_open())
                        {
                            static_cast<void>(file_.close(close_error));
                        }
                        std::error_code remove_error;
                        fs::remove(path_, remove_error);
                    }
                }
                auto file() -> asio::stream_file& { return file_; }

                auto publish(const fs::path& target, bool confirmed) -> bool
                {
                    file_.close();
                    std::error_code error;
#ifdef _WIN32
                    if (MoveFileExW(path_.c_str(), target.c_str(),
                                    confirmed ? MOVEFILE_REPLACE_EXISTING : 0) == FALSE)
                    {
                        error = {static_cast<int>(GetLastError()), std::system_category()};
                    }
#else
                    if (confirmed)
                    {
                        fs::rename(path_, target, error);
                    }
                    else
                    {
                        fs::create_hard_link(path_, target, error);
                    }
#endif
                    if (error)
                    {
                        if (!confirmed && error == std::errc::file_exists &&
                            fs::is_regular_file(target))
                        {
                            return false;
                        }
                        throw fs::filesystem_error("Publish upload", path_, target, error);
                    }
#ifdef _WIN32
                    path_.clear();
#else
                    if (confirmed)
                    {
                        path_.clear();
                    }
#endif
                    return true;
                }
        };
    } // namespace

    auto uploadFile(const UploadOptions& options, http::request_parser<http::empty_body>& header,
                    core::http::SSLSocketType& stream, beast::flat_buffer& buffer,
                    core::work::WorkManager& workers)
        -> boost::cobalt::task<std::pair<core::http::Request, bool>>
    {
        if (!header.chunked() &&
            header.content_length().value_or(std::uint64_t{0}) != options.size_)
        {
            throw boost::system::system_error(http::error::bad_content_length);
        }
        header.body_limit(options.size_);
        http::request_parser<BorrowedBody> parser{std::move(header)};
        // One body view per put(), including when multiple chunks are buffered.
        parser.eager(false);
        const auto active = workers.trackTransfer();
        const auto executor = co_await boost::cobalt::this_coro::executor;
        const auto stop = workers.stopToken();
        std::optional<TemporaryUpload> temporary;
        auto open = [&]
        {
            if (options.confirmed_ || !fs::is_regular_file(options.target_))
                temporary.emplace(options.target_.parent_path(), executor);
        };
        co_await core::work::run(workers, core::work::WorkKind::file, open, stop);
        // Do not hold a general worker or a permit while a slow peer supplies the body.
        std::exception_ptr failure;
        try
        {
            if (!parser.is_done() &&
                beast::iequals(parser.get()[http::field::expect], "100-continue"))
            {
                http::response<http::empty_body> response{http::status::continue_,
                                                          parser.get().version()};
                co_await http::async_write(stream, response, boost::cobalt::use_op);
            }

            std::uint64_t received = 0;
            constexpr std::size_t block_size = 64U * 1024U;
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
                    if (temporary)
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
            co_await core::work::run(workers, core::work::WorkKind::file, finish);
        }
        if (failure)
            std::rethrow_exception(failure);
        if (stop.stop_requested())
            throw core::work::WorkException(core::work::WorkError::cancelled);
        co_return std::pair{pro::make_proxy<core::http::proxy::Request>(std::move(parser.get())),
                            stored};
    }
} // namespace netdisk::service::http
