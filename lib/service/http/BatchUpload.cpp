#include "netdisk-cpp/core/http/Worker.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <array>

#include <boost/asio/connect_pipe.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/writable_pipe.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt/promise.hpp>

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
        auto startExtraction(asio::executor_arg_t, cobalt::executor, asio::thread_pool& workers,
                             asio::readable_pipe input, std::filesystem::path destination,
                             std::string method, compression::FileStarted started,
                             compression::ExtractionProgress progress)
            -> cobalt::promise<http::status>
        {
            auto work = [input = std::move(input), destination = std::move(destination),
                         method = std::move(method), started = std::move(started),
                         progress = std::move(progress)]() mutable
            {
                auto pipe = std::move(input);
                return extract(pipe, destination, method, started, progress);
            };
            co_return co_await core::http::runOnWorker(workers.get_executor(), std::move(work));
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
        auto extraction = startExtraction(asio::executor_arg, executor, workers, std::move(input),
                                          std::move(destination), std::move(method),
                                          std::move(file_started), std::move(progress));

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
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        std::exception_ptr worker_failure;
        http::status status{};
        try
        {
            status = co_await extraction;
        }
        catch (...)
        {
            worker_failure = std::current_exception();
        }
        if (read_failure)
            std::rethrow_exception(read_failure);
        if (worker_failure)
            std::rethrow_exception(worker_failure);
        co_return status;
    }
} // namespace netdisk::service::http
