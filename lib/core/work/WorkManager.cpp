#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/core/work/LoadMonitor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/this_coro.hpp>

namespace netdisk::core::work
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    using Clock = std::chrono::steady_clock;

    WorkException::WorkException(WorkError code)
        : std::runtime_error(code == WorkError::busy        ? "Worker queue full"
                             : code == WorkError::stopping  ? "Workers stopping"
                             : code == WorkError::timed_out ? "Worker deadline expired"
                                                            : "Work cancelled"),
          code_(code)
    {
    }

    auto modeName(WorkMode mode) -> std::string_view
    {
        switch (mode)
        {
        case WorkMode::automatic:
            return "auto";
        case WorkMode::dedicated:
            return "dedicated";
        case WorkMode::compact:
            return "compact";
        case WorkMode::shared:
            return "shared";
        }
        throw std::invalid_argument("Invalid --work-mode");
    }

    auto parseWorkMode(std::string_view name) -> WorkMode
    {
        for (auto mode :
             {WorkMode::automatic, WorkMode::dedicated, WorkMode::compact, WorkMode::shared})
            if (name == modeName(mode))
                return mode;
        throw std::invalid_argument("Invalid --work-mode (auto, dedicated, compact, shared)");
    }

    void WorkOptions::validate() const
    {
        (void)modeName(mode_);
        constexpr auto limit = std::numeric_limits<unsigned>::max() - 16;
        if (general_waiting_ > std::numeric_limits<unsigned>::max() - general_capacity_ ||
            general_capacity_ > limit || archive_threads_ > limit || upload_threads_ > limit ||
            extraction_threads_ > limit)
            throw std::invalid_argument("Worker capacity overflow");
        if (general_capacity_ < 2 || !archive_threads_ || !upload_threads_ ||
            !extraction_threads_ || login_threads_ != 1)
            throw std::invalid_argument("Invalid worker capacities");
    }

    namespace detail
    {
        struct Request
        {
                WorkKind kind_;
                std::stop_token stop_;
                Clock::time_point since_ = Clock::now();
                asio::experimental::concurrent_channel<void(boost::system::error_code, bool)>
                    ready_;
                asio::any_io_executor worker_;
                std::optional<WorkError> error_;
                bool granted_{};
                bool shareable_{};
                bool secondary_{};
                std::atomic_bool failed_{};
                std::atomic_bool occupied_{};

                Request(WorkKind kind, std::stop_token stop, const asio::any_io_executor& executor)
                    : kind_(kind), stop_(std::move(stop)), ready_(executor, 1)
                {
                }
        };

        // One FIFO per class, with round robin between archive directions. The head up to
        // capacity (including active leases) is admitted. The bounded tail waits asynchronously.
        struct Lane
        {
                asio::thread_pool pool_;
                unsigned capacity_;
                unsigned limit_;
                PoolStatistics stats_;
                std::deque<std::shared_ptr<Request>> queue_;
                unsigned next_{};
                // General uses two independent single-thread pools. Other lanes
                // dispatch directly to their fixed-size pool.
                std::unique_ptr<asio::thread_pool> extra_;
                bool extra_busy_{};
                bool creating_{};
                asio::any_io_executor shared_;
                std::uint64_t shared_tasks_{};

                void retire()
                {
                    if (stats_.target_ == 1 && extra_ && !extra_busy_)
                    {
                        stats_.threads_ = 1;
                        asio::post(pool_, [pool = std::move(extra_)] { pool->join(); });
                    }
                }

                Lane(unsigned threads, unsigned capacity, unsigned waiting)
                    : pool_(threads), capacity_(capacity), limit_(capacity + waiting),
                      stats_{.threads_ = threads, .target_ = threads}
                {
                }

                void count()
                {
                    const auto total = static_cast<unsigned>(queue_.size());
                    stats_.queued_ = std::min(total, capacity_ - stats_.running_);
                    stats_.waiting_ = total - stats_.queued_;
                    stats_.peak_waiting_ = std::max(stats_.peak_waiting_, stats_.waiting_);
                    stats_.peak_queued_ = std::max(stats_.queued_, stats_.peak_queued_);
                }

                auto select()
                {
                    if (queue_.front()->kind_ < WorkKind::stream_output ||
                        queue_.front()->kind_ > WorkKind::cached_directory)
                        return queue_.begin();
                    constexpr auto first = static_cast<unsigned>(WorkKind::stream_output);
                    for (unsigned i = 0; i < 3; ++i)
                    {
                        auto kind = static_cast<WorkKind>(first + next_);
                        next_ = (next_ + 1) % 3;
                        auto it = std::ranges::find_if(queue_, [&](const auto& r)
                                                       { return r->kind_ == kind; });
                        if (it != queue_.end())
                            return it;
                    }
                    return queue_.begin();
                }

                void dispatch()
                {
                    while (stats_.running_ < std::min(stats_.threads_, stats_.target_) &&
                           !queue_.empty())
                    {
                        auto it = select();
                        auto r = std::move(*it);
                        queue_.erase(it);
                        auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            Clock::now() - r->since_);
                        ++stats_.dispatched_;
                        stats_.total_wait_ += wait;
                        stats_.max_wait_ = std::max(stats_.max_wait_, wait);
                        if (shared_ && r->shareable_)
                        {
                            r->worker_ = shared_;
                            ++shared_tasks_;
                        }
                        else if (extra_ && !extra_busy_ && stats_.running_)
                        {
                            r->worker_ = extra_->get_executor();
                            extra_busy_ = true;
                            r->secondary_ = true;
                        }
                        else
                            r->worker_ = pool_.get_executor();
                        r->granted_ = true;
                        ++stats_.running_;
                        stats_.peak_running_ = std::max(stats_.running_, stats_.peak_running_);
                        r->ready_.try_send(boost::system::error_code{}, true);
                    }
                    count();
                }

                void cancel(Request& r, WorkError error)
                {
                    if (r.granted_ || r.error_)
                        return;
                    auto it = std::ranges::find_if(queue_, [&](const auto& item)
                                                   { return item.get() == &r; });
                    if (it == queue_.end())
                        return;
                    r.error_ = error;
                    r.ready_.try_send(boost::system::error_code{}, false);
                    ++stats_.cancelled_;
                    queue_.erase(it);
                    count();
                }
        };

        struct Scheduler : std::enable_shared_from_this<Scheduler>
        {
                std::mutex mutex_;
                asio::any_io_executor executor_;
                Lane general_, archive_, upload_, extraction_, login_;
                bool stopping_{};
                bool started_{};
                bool draining_{};
                std::list<asio::any_io_executor> admitted_;
                unsigned transfers_{};
                std::stop_source drain_, stop_;
                Clock::time_point deadline_ = Clock::time_point::max();
                WorkMode mode_;
                asio::steady_timer timer_;
                LoadMonitor monitor_;
                AutoController controller_;
                std::optional<unsigned> cpu_;
                std::uint64_t generation_{}, mode_changes_{}, target_changes_{},
                    provision_failures_{};
                std::string_view reason_ = "startup", last_adjustment_ = "startup";
                std::function<void(const WorkStatistics&)> observer_;

                Scheduler(asio::any_io_executor executor, const WorkOptions& options)
                    : executor_(std::move(executor)),
                      general_(1, options.general_capacity_, options.general_waiting_),
                      archive_(options.archive_threads_, options.archive_threads_, 8),
                      upload_(options.upload_threads_, options.upload_threads_, 4),
                      extraction_(options.extraction_threads_, options.extraction_threads_, 4),
                      login_(1, 1, 16), mode_(options.mode_), timer_(executor_)
                {
                    if (mode_ == WorkMode::automatic || mode_ == WorkMode::dedicated)
                    {
                        general_.extra_ = std::make_unique<asio::thread_pool>(1);
                        general_.stats_.threads_ = general_.stats_.target_ = 2;
                    }
                    else if (mode_ == WorkMode::shared)
                        general_.shared_ = executor_;
                }

                auto snapshot() const -> WorkStatistics
                {
                    return {general_.stats_,
                            archive_.stats_,
                            upload_.stats_,
                            extraction_.stats_,
                            login_.stats_,
                            mode_,
                            cpu_,
                            controller_.cooldown(Clock::now()),
                            mode_changes_,
                            target_changes_,
                            general_.shared_tasks_,
                            transfers_,
                            reason_,
                            provision_failures_,
                            last_adjustment_};
                }

                void resize(unsigned target)
                {
                    auto& lane = general_;
                    lane.stats_.target_ = target;
                    lane.retire();
                    if (target == 1 || lane.extra_ || lane.creating_)
                        return;
                    lane.creating_ = true;
                    // Creating and joining a native thread must never block the network strand.
                    // The coordinator joins the primary pool before destroying this scheduler.
                    asio::post(lane.pool_,
                               [this]
                               {
                                   std::unique_ptr<asio::thread_pool> extra;
                                   try
                                   {
                                       extra = std::make_unique<asio::thread_pool>(1);
                                   }
                                   catch (const std::exception&)
                                   {
                                       // Degrade to one worker. Auto will retry at its next sample.
                                       std::lock_guard lock(mutex_);
                                       ++provision_failures_;
                                       general_.creating_ = false;
                                       return;
                                   }
                                   std::lock_guard lock(mutex_);
                                   general_.creating_ = false;
                                   if (!stopping_ && general_.stats_.target_ == 2 && extra)
                                   {
                                       general_.extra_ = std::move(extra);
                                       general_.stats_.threads_ = 2;
                                       general_.dispatch();
                                   }
                               });
                }

                void schedule()
                {
                    if (!started_ || draining_ || mode_ != WorkMode::automatic)
                        return;
                    timer_.expires_after(std::chrono::seconds(1));
                    timer_.async_wait(
                        [weak = weak_from_this(),
                         generation = generation_](boost::system::error_code ec)
                        {
                            if (ec)
                                return;
                            auto self = weak.lock();
                            if (!self)
                                return;
                            const auto times = LoadMonitor::systemTimes();
                            std::unique_lock lock(self->mutex_);
                            if (generation != self->generation_)
                                return;
                            const auto now = Clock::now();
                            const bool available = self->cpu_.has_value();
                            const bool changed = WorkManager::applyLoad(
                                *self, now, self->monitor_.sample(now, times));
                            if (!changed)
                                self->reason_ = self->cpu_ ? "sample" : "sample-unavailable";
                            self->schedule();
                            if (self->observer_ &&
                                (changed || available != self->cpu_.has_value() || !self->sampled_))
                            {
                                self->sampled_ = true;
                                auto snapshot = self->snapshot();
                                lock.unlock();
                                self->observer_(snapshot);
                            }
                        });
                }

                bool sampled_{};

                void resetMonitor()
                {
                    ++generation_;
                    timer_.cancel();
                    sampled_ = false;
                    controller_ = {};
                    monitor_ = {};
                    cpu_.reset();
                    if (mode_ == WorkMode::automatic)
                        monitor_.sample(Clock::now(), LoadMonitor::systemTimes());
                    schedule();
                }

                auto lane(WorkKind kind) -> Lane&
                {
                    switch (kind)
                    {
                    case WorkKind::login:
                        return login_;
                    case WorkKind::upload:
                        return upload_;
                    case WorkKind::extraction:
                        return extraction_;
                    case WorkKind::stream_input:
                    case WorkKind::stream_output:
                    case WorkKind::cached_directory:
                        return archive_;
                    default:
                        return general_;
                    }
                }

                auto lanes()
                {
                    return std::array{&general_, &archive_, &upload_, &extraction_, &login_};
                }

                void idle()
                {
                    if (!draining_ || stopping_ || !admitted_.empty() || transfers_)
                        return;
                    for (auto* group : lanes())
                        if (group->stats_.running_ || !group->queue_.empty())
                            return;
                    timer_.cancel();
                }

                void stop(WorkError reason) noexcept
                {
                    {
                        std::lock_guard lock(mutex_);
                        if (stopping_)
                            return;
                        stopping_ = true;
                        ++generation_;
                        timer_.cancel();
                        for (auto* group : lanes())
                            while (!group->queue_.empty())
                                group->cancel(*group->queue_.front(), reason);
                    }
                    // A stop callback may synchronously take mutex_ to remove its waiter.
                    drain_.request_stop();
                    stop_.request_stop();
                }
        };

        struct Activity
        {
                std::shared_ptr<Scheduler> owner_;
                std::list<asio::any_io_executor>::iterator position_;
                bool transfer_;

                Activity(std::shared_ptr<Scheduler> owner, asio::any_io_executor strand)
                    : owner_(std::move(owner)), transfer_(!strand)
                {
                    std::lock_guard lock(owner_->mutex_);
                    if (owner_->stopping_ || owner_->draining_)
                        throw WorkException(WorkError::stopping);
                    if (transfer_)
                        ++owner_->transfers_;
                    else
                        position_ =
                            owner_->admitted_.insert(owner_->admitted_.end(), std::move(strand));
                }

                ~Activity()
                {
                    std::lock_guard lock(owner_->mutex_);
                    if (transfer_)
                        --owner_->transfers_;
                    else
                        owner_->admitted_.erase(position_);
                    owner_->idle();
                }
        };

        struct Lease
        {
                std::shared_ptr<Scheduler> scheduler_;
                std::shared_ptr<Request> request_;
                asio::executor_work_guard<asio::any_io_executor> guard_;

                Lease(std::shared_ptr<Scheduler> scheduler, std::shared_ptr<Request> request)
                    : scheduler_(std::move(scheduler)), request_(std::move(request)),
                      guard_(scheduler_->executor_)
                {
                }

                ~Lease()
                {
                    std::lock_guard lock(scheduler_->mutex_);
                    auto& lane = scheduler_->lane(request_->kind_);
                    if (!request_->granted_)
                    {
                        lane.cancel(*request_, WorkError::cancelled);
                        scheduler_->idle();
                        return;
                    }
                    auto& stats = lane.stats_;
                    --stats.running_;
                    if (request_->secondary_)
                        lane.extra_busy_ = false;
                    lane.retire();
                    if (request_->stop_.stop_requested() || request_->error_)
                        ++stats.cancelled_;
                    else if (request_->failed_)
                        ++stats.failed_;
                    else
                        ++stats.completed_;
                    lane.dispatch();
                    scheduler_->idle();
                }
        };
    } // namespace detail

    WorkPermit::WorkPermit(std::shared_ptr<detail::Lease> lease) : lease_(std::move(lease)) {}
    auto WorkPermit::executor() const -> asio::any_io_executor { return lease_->request_->worker_; }
    void WorkPermit::fail() const noexcept { lease_->request_->failed_ = true; }

    void WorkPermit::beginCall() const
    {
        if (lease_->request_->occupied_.exchange(true))
            throw std::logic_error("Concurrent work on one permit");
    }

    void WorkPermit::endCall() const noexcept { lease_->request_->occupied_ = false; }

    void WorkPermit::startProducer(boost::asio::any_completion_handler<void()> produce) const
    {
        beginCall();
        asio::post(executor(),
                   [keep = lease_, job = std::move(produce)]() mutable
                   {
                       try
                       {
                           job();
                       }
                       catch (...)
                       {
                           keep->request_->failed_ = true;
                       }
                   });
    }

    WorkManager::WorkManager(asio::any_io_executor executor, WorkOptions options)
    {
        options.validate();
        scheduler_ = std::make_shared<detail::Scheduler>(std::move(executor), options);
    }
    WorkManager::~WorkManager()
    {
        requestStop();
        join();
    }

    auto WorkManager::acquire(WorkKind kind, std::stop_token stop, WorkPolicy policy)
        -> cobalt::task<WorkPermit>
    {
        auto scheduler = scheduler_;
        const auto executor = co_await cobalt::this_coro::executor;
        auto request = std::make_shared<detail::Request>(kind, stop, executor);
        request->shareable_ = kind == WorkKind::compute && policy == WorkPolicy::shareable;
        auto lease = std::make_shared<detail::Lease>(scheduler, request);
        auto& lane = scheduler->lane(kind);
        {
            std::lock_guard lock(scheduler->mutex_);
            if (stop.stop_requested())
                throw WorkException(WorkError::cancelled);
            if (scheduler->draining_ &&
                (Clock::now() >= scheduler->deadline_ || kind == WorkKind::upload ||
                 kind == WorkKind::extraction ||
                 std::ranges::find(scheduler->admitted_, executor) == scheduler->admitted_.end()))
            {
                ++lane.stats_.rejected_;
                throw WorkException(Clock::now() >= scheduler->deadline_ ? WorkError::timed_out
                                                                         : WorkError::stopping);
            }
            // A whole 16-file batch can reach open or publish in one network turn.
            // Keep the ordinary admission limit for control requests and every other pool.
            const auto limit = kind == WorkKind::file && policy == WorkPolicy::admitted_transfer
                                   ? std::max(lane.limit_, 16U)
                                   : lane.limit_;
            if (scheduler->stopping_ || lane.queue_.size() + lane.stats_.running_ >= limit)
            {
                ++lane.stats_.rejected_;
                throw WorkException(scheduler->stopping_ ? WorkError::stopping : WorkError::busy);
            }
            lane.queue_.push_back(request);
            ++lane.stats_.submitted_;
            lane.dispatch();
            if (request->granted_)
                co_return WorkPermit(std::move(lease));
        }
        std::stop_callback cancel(stop,
                                  [&]
                                  {
                                      std::lock_guard lock(scheduler->mutex_);
                                      lane.cancel(*request, WorkError::cancelled);
                                  });
        auto [ec, ready] = co_await request->ready_.async_receive(asio::as_tuple(cobalt::use_op));
        {
            std::lock_guard lock(scheduler->mutex_);
            if (ec || !ready || stop.stop_requested() || scheduler->stopping_)
            {
                // A channel cancelled by its associated slot is still in the FIFO. Unlink
                // before publishing the error, or a later release would grant an orphaned slot.
                auto error = scheduler->stopping_ ? WorkError::stopping : WorkError::cancelled;
                if (!request->granted_)
                    lane.cancel(*request, error);
                else
                    request->error_ = error;
                throw WorkException(*request->error_);
            }
        }
        co_return WorkPermit(std::move(lease));
    }

    auto WorkManager::applyLoad(detail::Scheduler& scheduler, Clock::time_point now,
                                std::optional<unsigned> load) -> bool
    {
        // Only called under the scheduler lock, after validating the timer generation.
        scheduler.cpu_ = load;
        const auto& stats = scheduler.general_.stats_;
        const auto target = scheduler.controller_.update(now, load, stats.running_ + stats.queued_);
        const bool changed = target != stats.target_;
        if (changed)
        {
            ++scheduler.target_changes_;
            scheduler.last_adjustment_ = scheduler.reason_ = target == 1 ? "high-load" : "low-load";
        }
        scheduler.resize(target);
        return changed;
    }

    auto WorkManager::statistics() const -> WorkStatistics
    {
        auto& s = *scheduler_;
        std::lock_guard lock(s.mutex_);
        return s.snapshot();
    }

    void WorkManager::start(std::function<void(const WorkStatistics&)> observer)
    {
        auto& s = *scheduler_;
        std::unique_lock lock(s.mutex_);
        if (s.started_ || s.stopping_)
            throw std::logic_error("Workers already started or stopped");
        s.started_ = true;
        s.observer_ = std::move(observer);
        s.resetMonitor();
        const auto stats = s.snapshot();
        lock.unlock();
        if (s.observer_)
            s.observer_(stats);
    }

    auto WorkManager::trySetMode(WorkMode mode) -> ModeChangeResult
    {
        (void)modeName(mode);
        auto& s = *scheduler_;
        std::unique_lock lock(s.mutex_);
        if (s.stopping_ || s.draining_)
            return ModeChangeResult::stopping;
        if (mode == s.mode_)
            return ModeChangeResult::unchanged;
        if (s.transfers_)
            return ModeChangeResult::busy;
        for (auto* lane : s.lanes())
            if (lane->stats_.running_ || !lane->queue_.empty())
                return ModeChangeResult::busy;
        s.last_adjustment_ = s.reason_ = "manual";
        s.mode_ = mode;
        ++s.mode_changes_;
        s.general_.shared_ = mode == WorkMode::shared ? s.executor_ : asio::any_io_executor{};
        s.resize(mode == WorkMode::compact || mode == WorkMode::shared ? 1 : 2);
        s.resetMonitor();
        const auto stats = s.snapshot();
        auto observer = s.observer_;
        lock.unlock();
        if (observer)
            observer(stats);
        return ModeChangeResult::applied;
    }

    auto WorkManager::admit(asio::any_io_executor strand) -> std::shared_ptr<detail::Activity>
    {
        if (!strand)
            throw std::invalid_argument("Missing request executor");
        return std::make_shared<detail::Activity>(scheduler_, std::move(strand));
    }

    auto WorkManager::trackTransfer() -> std::shared_ptr<detail::Activity>
    {
        return std::make_shared<detail::Activity>(scheduler_, asio::any_io_executor{});
    }

    auto WorkManager::stopToken() const noexcept -> std::stop_token
    {
        return scheduler_->stop_.get_token();
    }
    auto WorkManager::drainToken() const noexcept -> std::stop_token
    {
        return scheduler_->drain_.get_token();
    }

    void WorkManager::beginDrain(Clock::time_point deadline)
    {
        auto& s = *scheduler_;
        {
            std::lock_guard lock(s.mutex_);
            if (s.draining_ || s.stopping_)
                return;
            s.draining_ = true;
            ++s.generation_;
            s.deadline_ = deadline;
            s.timer_.expires_at(deadline);
            s.timer_.async_wait(
                [weak = s.weak_from_this()](boost::system::error_code ec)
                {
                    if (!ec)
                        if (auto owner = weak.lock())
                            owner->stop(WorkError::timed_out);
                });
            s.idle();
        }
        s.drain_.request_stop();
    }

    void WorkManager::requestStop() noexcept { scheduler_->stop(WorkError::stopping); }

    void WorkManager::join()
    {
        for (auto* lane : scheduler_->lanes())
            lane->pool_.join();
        if (scheduler_->general_.extra_)
            scheduler_->general_.extra_->join();
        std::lock_guard lock(scheduler_->mutex_);
        for (auto* lane : scheduler_->lanes())
            lane->stats_.threads_ = 0;
    }
} // namespace netdisk::core::work
