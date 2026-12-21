#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveBuffer.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <array>
#include <utility>

#include <boost/cobalt/promise.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace compression = utils::compression;

    namespace
    {
        constexpr std::size_t block_size = 64U * 1024U;

        using transfer::ArchiveBuffer;

        auto extract(ArchiveBuffer& input, const std::filesystem::path& destination,
                     std::string_view method, const compression::FileStarted& file_started,
                     const compression::ExtractionProgress& progress) -> http::status
        {
            try
            {
                compression::extractArchive([&input](std::span<char> block) -> std::size_t
                                            { return input.read(block); }, destination, method,
                                            file_started, progress);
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
        auto
        startExtraction(asio::executor_arg_t, cobalt::executor,
                        const core::work::WorkPermit& permit, std::shared_ptr<ArchiveBuffer> input,
                        std::filesystem::path destination, std::string method,
                        compression::FileStarted started, compression::ExtractionProgress progress)
            -> cobalt::promise<http::status>
        {
            boost::scope::scope_exit finish([&]() -> void { input->finishReading(); });
            auto work = [input, destination = std::move(destination), method = std::move(method),
                         started = std::move(started), progress = std::move(progress)]() mutable
            { return extract(*input, destination, method, started, progress); };
            co_return co_await core::work::run(permit, std::move(work));
        }
    } // namespace

    auto receiveBatchArchive(core::http::StreamSource source, std::filesystem::path destination,
                             std::string method, const core::work::WorkPermit& permit,
                             compression::FileStarted file_started,
                             compression::ExtractionProgress progress) -> cobalt::task<http::status>
    {
        const auto executor = co_await cobalt::this_coro::executor;
        auto buffer = std::make_shared<ArchiveBuffer>(executor);
        auto extraction =
            startExtraction(asio::executor_arg, executor, permit, buffer, std::move(destination),
                            std::move(method), std::move(file_started), std::move(progress));

        std::array<char, block_size> block{};
        std::exception_ptr read_failure;
        try
        {
            while (const auto size = co_await source(block))
            {
                // libarchive can finish before the HTTP body (e.g. tar padding).
                // Consume the remaining body so that the next request starts at its header.
                co_await buffer->write(std::span(block).first(size));
            }
        }
        catch (...)
        {
            read_failure = std::current_exception();
        }
        buffer->finishWriting();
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
