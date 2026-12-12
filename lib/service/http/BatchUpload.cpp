#include "netdisk-cpp/core/http/Worker.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <utility>

#include <boost/asio/experimental/concurrent_channel.hpp>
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

        // One HTTP producer and one blocking archive reader per transfer.
        class ArchiveBuffer
        {
            public:
                explicit ArchiveBuffer(const cobalt::executor& executor) : writable_(executor, 1) {}

                auto write(std::span<const char> bytes) -> cobalt::task<void>
                {
                    for (;;)
                    {
                        {
                            std::scoped_lock lock(mutex_);
                            if (reader_done_)
                            {
                                co_return;
                            }
                            if (bytes.size() <= storage_.size() - size_)
                            {
                                const auto tail = (head_ + size_) % storage_.size();
                                const auto first = std::min(bytes.size(), storage_.size() - tail);
                                std::ranges::copy(bytes.first(first),
                                                  std::span(storage_).subspan(tail).begin());
                                std::ranges::copy(bytes.subspan(first), storage_.begin());
                                size_ += bytes.size();
                                break;
                            }
                            writer_waiting_ = true;
                        }
                        co_await writable_.async_receive(cobalt::use_op);
                    }
                    readable_.notify_one();
                }

                auto read(std::span<char> out) -> std::size_t
                {
                    std::unique_lock lock(mutex_);
                    readable_.wait(lock, [&]() -> bool { return size_ != 0 || writer_done_; });
                    const auto count = std::min({out.size(), size_, storage_.size() - head_});
                    std::ranges::copy(std::span(storage_).subspan(head_, count), out.begin());
                    head_ = (head_ + count) % storage_.size();
                    size_ -= count;
                    const bool wake = std::exchange(writer_waiting_, false);
                    lock.unlock();
                    if (wake)
                    {
                        writable_.try_send(boost::system::error_code{}, true);
                    }
                    return count;
                }

                void finishWriting()
                {
                    {
                        std::scoped_lock lock(mutex_);
                        writer_done_ = true;
                    }
                    readable_.notify_one();
                }

                void finishReading()
                {
                    {
                        std::scoped_lock lock(mutex_);
                        reader_done_ = true;
                        if (!std::exchange(writer_waiting_, false))
                        {
                            return;
                        }
                    }
                    writable_.try_send(boost::system::error_code{}, true);
                }

            private:
                std::array<char, 4 * block_size> storage_{};
                std::size_t head_{};
                std::size_t size_{};
                std::mutex mutex_;
                std::condition_variable readable_;
                asio::experimental::concurrent_channel<void(boost::system::error_code, bool)>
                    writable_;
                bool writer_waiting_{};
                bool writer_done_{};
                bool reader_done_{};
        };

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
        auto startExtraction(asio::executor_arg_t, cobalt::executor, asio::thread_pool& workers,
                             std::shared_ptr<ArchiveBuffer> input,
                             std::filesystem::path destination, std::string method,
                             compression::FileStarted started,
                             compression::ExtractionProgress progress)
            -> cobalt::promise<http::status>
        {
            boost::scope::scope_exit finish([&]() -> void { input->finishReading(); });
            auto work = [input, destination = std::move(destination), method = std::move(method),
                         started = std::move(started), progress = std::move(progress)]() mutable
            { return extract(*input, destination, method, started, progress); };
            co_return co_await core::http::runOnWorker(workers.get_executor(), std::move(work));
        }
    } // namespace

    auto receiveBatchArchive(core::http::StreamSource source, std::filesystem::path destination,
                             std::string method, asio::thread_pool& workers,
                             compression::FileStarted file_started,
                             compression::ExtractionProgress progress) -> cobalt::task<http::status>
    {
        const auto executor = co_await cobalt::this_coro::executor;
        auto buffer = std::make_shared<ArchiveBuffer>(executor);
        auto extraction =
            startExtraction(asio::executor_arg, executor, workers, buffer, std::move(destination),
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
