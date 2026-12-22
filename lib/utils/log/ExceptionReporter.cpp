#include "netdisk-cpp/utils/log/ExceptionReporter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <boost/stacktrace/stacktrace.hpp>

#include <spdlog/spdlog.h>

namespace netdisk::utils::log
{
    namespace
    {
        constexpr std::size_t max_pending = 128;
        constexpr std::size_t max_message = 4096;
        constexpr std::size_t max_frames = 128;

        struct Record
        {
                std::shared_ptr<spdlog::logger> logger_;
                std::string stage_;
                std::string message_;
                std::array<boost::stacktrace::frame::native_frame_ptr_t, max_frames> frames_{};
        };

        void capture(Record& record, const std::exception_ptr& failure)
        {
            try
            {
                std::rethrow_exception(failure);
            }
            catch (const std::exception& error)
            {
                record.message_ = std::string_view(error.what()).substr(0, max_message);
                const auto trace = boost::stacktrace::stacktrace::from_current_exception();
                for (std::size_t i = 0; i < std::min(trace.size(), max_frames); ++i)
                    record.frames_[i] = trace[i].address();
            }
            catch (...)
            {
                record.message_ = "unknown exception";
            }
        }

        void report(const Record& record, bool resolve)
        {
            std::string symbols;
            if (resolve && record.frames_.front())
            {
                try
                {
                    const auto trace = boost::stacktrace::stacktrace::from_dump(
                        record.frames_.data(), sizeof(record.frames_));
                    symbols = boost::stacktrace::to_string(trace);
                }
                catch (...)
                {
                    // An unavailable symbolizer must not suppress the exception summary.
                }
            }
            SPDLOG_LOGGER_ERROR(record.logger_, "{}: {}{}{}", record.stage_, record.message_,
                                symbols.empty() ? "" : "\n", symbols);
        }
    } // namespace

    struct ExceptionReporter::State
    {
            std::mutex mutex_;
            std::condition_variable_any ready_;
            std::deque<Record> pending_;
            std::atomic_size_t dropped_{};
            // Destroy first so the consumer is stopped and joined before releasing its queue.
            std::jthread worker_;

            void run(std::stop_token stop)
            {
                for (;;)
                {
                    std::unique_lock lock(mutex_);
                    if (!ready_.wait(lock, stop, [this] { return !pending_.empty(); }))
                        return;
                    auto record = std::move(pending_.front());
                    pending_.pop_front();
                    lock.unlock();

                    try
                    {
                        // During shutdown only finish the active lookup and drain summaries.
                        report(record, !stop.stop_requested());
                        if (const auto dropped = dropped_.exchange(0))
                            SPDLOG_LOGGER_WARN(record.logger_, "Dropped {} exception reports",
                                               dropped);
                    }
                    catch (...)
                    {
                        // Never report a logger failure through the same logger.
                        ++dropped_;
                    }
                }
            }
    };

    ExceptionReporter::ExceptionReporter() : state_(std::make_unique<State>()) {}
    ExceptionReporter::~ExceptionReporter() = default;

    void ExceptionReporter::trySubmit(const std::shared_ptr<spdlog::logger>& logger,
                                      std::string_view stage,
                                      const std::exception_ptr& failure) noexcept
    {
        if (!failure || !logger || !logger->should_log(spdlog::level::err))
            return;
        auto& state = *state_;
        try
        {
            Record record{logger, std::string(stage), {}};
            capture(record, failure);
            std::unique_lock lock(state.mutex_, std::try_to_lock);
            if (!lock || state.pending_.size() >= max_pending)
            {
                ++state.dropped_;
                return;
            }
            if (!state.worker_.joinable())
                state.worker_ = std::jthread([&state](std::stop_token stop) { state.run(stop); });
            state.pending_.push_back(std::move(record));
            lock.unlock();
            state.ready_.notify_one();
        }
        catch (...)
        {
            ++state.dropped_;
        }
    }
} // namespace netdisk::utils::log
