#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <array>

#include <boost/asio/connect_pipe.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/writable_pipe.hpp>
#include <boost/asio/write.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace compression = utils::compression;

    namespace
    {
        constexpr std::size_t block_size = 64U * 1024U;

        auto extract(asio::readable_pipe& input, const std::filesystem::path& destination,
                     std::string_view method, const compression::FileStarted& file_started,
                     const compression::ExtractionProgress& progress) -> http::status
        {
            try
            {
                compression::extractArchive(
                    [&input](std::span<char> block) -> std::size_t
                    {
                        boost::system::error_code error;
                        const auto size =
                            input.read_some(asio::buffer(block.data(), block.size()), error);
                        if (error.failed() && error != asio::error::eof &&
                            error != asio::error::broken_pipe)
                        {
                            throw boost::system::system_error(error);
                        }
                        return size;
                    },
                    destination, method, file_started, progress);
            }
            catch (const compression::InvalidArchive&)
            {
                return http::status::bad_request;
            }
            catch (const std::system_error& error)
            {
                const auto code = error.code();
                if (code == std::errc::file_exists || code == std::errc::not_a_directory ||
                    code == std::errc::too_many_symbolic_link_levels ||
                    code == std::errc::device_or_resource_busy)
                {
                    return http::status::conflict;
                }
                if (code == std::errc::permission_denied)
                {
                    return http::status::forbidden;
                }
                throw;
            }
            return http::status::ok;
        }
    } // namespace

    auto receiveBatchArchive(core::http::StreamSource source, std::filesystem::path destination,
                             std::string method, asio::thread_pool& workers,
                             compression::FileStarted file_started,
                             compression::ExtractionProgress progress) -> cobalt::task<http::status>
    {
        const auto executor = co_await cobalt::this_coro::executor;
        asio::readable_pipe input(executor);
        asio::writable_pipe output(executor);
        asio::connect_pipe(input, output);
        using Completion = asio::experimental::concurrent_channel<void(
            boost::system::error_code, std::exception_ptr, http::status)>;
        auto completion = std::make_shared<Completion>(executor, 1);
        asio::post(workers,
                   [pipe = std::move(input), target = std::move(destination),
                    format = std::move(method), file_started = std::move(file_started),
                    progress = std::move(progress), completion]() mutable -> void
                   {
                       std::exception_ptr failure;
                       auto status = http::status::internal_server_error;
                       try
                       {
                           status = extract(pipe, target, format, file_started, progress);
                       }
                       catch (...)
                       {
                           failure = std::current_exception();
                       }
                       boost::system::error_code ignored;
                       static_cast<void>(pipe.close(ignored));
                       completion->try_send(boost::system::error_code{}, failure, status);
                   });

        std::array<char, block_size> block{};
        boost::system::error_code ignored;
        std::exception_ptr read_failure;
        try
        {
            while (const auto size = co_await source(block))
            {
                // libarchive can finish before the HTTP body (e.g. tar padding).
                // Consume the remaining body so that the next request starts at its header.
                if (!output.is_open())
                {
                    continue;
                }
                auto [error, written] = co_await asio::async_write(
                    output, asio::buffer(block.data(), size), asio::as_tuple(cobalt::use_op));
                if (error)
                {
                    if (error != asio::error::broken_pipe && error != asio::error::eof
#ifdef _WIN32
                        && error != boost::system::error_code(ERROR_NO_DATA,
                                                              boost::system::system_category())
#endif
                    )
                        throw boost::system::system_error(error);
                    static_cast<void>(output.close(ignored));
                }
            }
        }
        catch (...)
        {
            read_failure = std::current_exception();
        }
        if (output.is_open())
        {
            static_cast<void>(output.close(ignored));
        }
        auto [error, worker_failure, status] =
            co_await completion->async_receive(asio::as_tuple(cobalt::use_op));
        if (read_failure)
        {
            std::rethrow_exception(read_failure);
        }
        if (error)
        {
            throw boost::system::system_error(error);
        }
        if (worker_failure)
        {
            std::rethrow_exception(worker_failure);
        }
        co_return status;
    }
} // namespace netdisk::service::http
