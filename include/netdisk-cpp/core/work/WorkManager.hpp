#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string_view>

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    class TransferResourceManager;
}

namespace netdisk::core::work
{
    enum class WorkMode : std::uint8_t
    {
        automatic,
        dedicated,
        compact,
        shared
    };
    enum class ModeChangeResult : std::uint8_t
    {
        applied,
        unchanged,
        busy,
        stopping
    };
    enum class WorkPolicy : std::uint8_t
    {
        requires_worker,
        shareable,
        // File operations after transfer admission may wait in the bounded FIFO tail.
        admitted_transfer
    };
    auto parseWorkMode(std::string_view name) -> WorkMode;
    auto modeName(WorkMode mode) -> std::string_view;

    enum class WorkKind : std::uint8_t
    {
        file,
        compute,
        stream_output,
        stream_input,
        cached_directory,
        upload,
        extraction,
        login
    };

    enum class WorkError : std::uint8_t
    {
        busy,
        cancelled,
        stopping,
        timed_out
    };

    class WorkException : public std::runtime_error
    {
        public:
            explicit WorkException(WorkError code);
            [[nodiscard]] auto code() const noexcept -> WorkError { return code_; }

        private:
            WorkError code_;
    };

    struct WorkOptions
    {
            WorkMode mode_ = WorkMode::automatic;
            unsigned general_capacity_ = 4;
            unsigned general_waiting_ = 8;
            unsigned archive_threads_ = 4;
            unsigned upload_threads_ = 2;
            unsigned extraction_threads_ = 2;
            unsigned login_threads_ = 1;
            void validate() const;
    };

    struct PoolStatistics
    {
            unsigned threads_{};
            unsigned target_{};
            unsigned running_{};
            unsigned queued_{};
            unsigned waiting_{};
            unsigned peak_running_{};
            unsigned peak_queued_{};
            unsigned peak_waiting_{};
            std::uint64_t dispatched_{};
            std::uint64_t submitted_{};
            std::uint64_t completed_{};
            std::uint64_t cancelled_{};
            std::uint64_t failed_{};
            std::uint64_t rejected_{};
            std::chrono::nanoseconds total_wait_{};
            std::chrono::nanoseconds max_wait_{};
            [[nodiscard]] auto averageWait() const noexcept -> std::chrono::nanoseconds
            {
                return dispatched_ ? total_wait_ / static_cast<std::int64_t>(dispatched_)
                                   : std::chrono::nanoseconds{};
            }
    };

    struct WorkStatistics
    {
            PoolStatistics general_, archive_, upload_, extraction_, login_;
            WorkMode mode_ = WorkMode::automatic;
            std::optional<unsigned> cpu_busy_;
            unsigned cooldown_seconds_{};
            std::uint64_t mode_changes_{};
            std::uint64_t target_changes_{};
            std::uint64_t shared_tasks_{};
            unsigned transfers_{};
            std::string_view reason_ = "startup";
            std::uint64_t provision_failures_{};
            std::string_view last_adjustment_ = "startup";
            [[nodiscard]] auto outstanding() const noexcept -> std::uint64_t
            {
                std::uint64_t count{};
                for (auto* pool : {&general_, &archive_, &upload_, &extraction_, &login_})
                    count += pool->running_ + pool->waiting_ + pool->queued_;
                return count;
            }
    };

    namespace detail
    {
        struct Scheduler;
        struct Lease;
        struct Activity;
        struct Worker;
    } // namespace detail

    class WorkPermit
    {
        public:
            WorkPermit(WorkPermit&&) noexcept = default;
            auto operator=(WorkPermit&&) noexcept -> WorkPermit& = default;
            WorkPermit(const WorkPermit&) = delete;
            auto operator=(const WorkPermit&) -> WorkPermit& = delete;
            // A pipe producer can outlive its reader. It retains the slot until it exits.
            void startProducer(boost::asio::any_completion_handler<void()> produce) const;

        private:
            friend class WorkManager;
            friend struct detail::Worker;
            explicit WorkPermit(std::shared_ptr<detail::Lease> lease);
            auto executor() const -> boost::asio::any_io_executor;
            void fail() const noexcept;
            void beginCall() const;
            void endCall() const noexcept;
            std::shared_ptr<detail::Lease> lease_;
    };

    class WorkManager
    {
        public:
            explicit WorkManager(boost::asio::any_io_executor executor, WorkOptions options = {});
            WorkManager(const WorkManager&) = delete;
            auto operator=(const WorkManager&) -> WorkManager& = delete;
            ~WorkManager();

            // Installed before serving. Shared by inbound handlers and outbound jobs.
            std::shared_ptr<service::transfer::TransferResourceManager> transfers_;
            void start(std::function<void(const WorkStatistics&)> observer = {});
            auto trySetMode(WorkMode mode) -> ModeChangeResult;
            auto acquire(WorkKind kind, std::stop_token stop = {},
                         WorkPolicy policy = WorkPolicy::requires_worker)
                -> boost::cobalt::task<WorkPermit>;
            [[nodiscard]] auto statistics() const -> WorkStatistics;
            // A request owns its strand from acceptance through the last response write.
            [[nodiscard]] auto admit(boost::asio::any_io_executor strand)
                -> std::shared_ptr<detail::Activity>;
            [[nodiscard]] auto trackTransfer() -> std::shared_ptr<detail::Activity>;
            [[nodiscard]] auto stopToken() const noexcept -> std::stop_token;
            [[nodiscard]] auto drainToken() const noexcept -> std::stop_token;
            void beginDrain(std::chrono::steady_clock::time_point deadline);
            void requestStop() noexcept;
            void join();

        private:
            friend struct detail::Scheduler;
            friend struct WorkManagerTest;
            static auto applyLoad(detail::Scheduler& scheduler,
                                  std::chrono::steady_clock::time_point now,
                                  std::optional<unsigned> load) -> bool;
            std::shared_ptr<detail::Scheduler> scheduler_;
    };
} // namespace netdisk::core::work
