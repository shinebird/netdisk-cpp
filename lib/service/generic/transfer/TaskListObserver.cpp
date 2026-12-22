#include "netdisk-cpp/service/generic/transfer/TaskListObserver.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/this_coro.hpp>

namespace netdisk::service::transfer
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace
    {
        using Clock = std::chrono::steady_clock;
        constexpr auto heartbeat = std::chrono::seconds(10);
        constexpr auto interval = std::chrono::milliseconds(500);
        constexpr std::size_t per_owner = 16, per_server = 128;

        class Subscription final : public TaskSubscription
        {
                asio::experimental::concurrent_channel<void(boost::system::error_code, bool)> wake_;
                std::mutex mutex_;
                SharedTaskView latest_;

            public:
                std::function<void()> release_;
                std::atomic_bool detached_{};
                explicit Subscription(const cobalt::executor& ex) : wake_(ex, 1) {}
                ~Subscription() override { detach(); }

                void detach() override
                {
                    if (release_ && !detached_.exchange(true))
                        release_();
                }

                void publish(const SharedTaskView& view)
                {
                    {
                        std::lock_guard lock(mutex_);
                        latest_ = view;
                    }
                    // A full channel already has a wake pending. Never enqueue a snapshot.
                    wake_.try_send(boost::system::error_code{}, true);
                }

                auto next() -> cobalt::task<SharedTaskView> override
                {
                    for (;;)
                    {
                        const auto [ec, ready] =
                            co_await wake_.async_receive(asio::as_tuple(cobalt::use_op));
                        if (ec)
                            co_return nullptr;
                        std::lock_guard lock(mutex_);
                        if (latest_)
                            co_return std::exchange(latest_, {});
                    }
                }
        };
    } // namespace

    auto taskChanges(const TaskView* previous, const TaskView& current) -> TaskListUpdate
    {
        TaskListUpdate update;
        if (!previous)
        {
            update.snapshot_ = true;
            update.upsert_ = current;
            return update;
        }
        std::map<std::string_view, const TaskSnapshot*> before;
        for (const auto& item : *previous)
            before.emplace(item.id_, &item);
        bool reorder = previous->size() != current.size();
        std::size_t index{};
        for (const auto& item : current)
        {
            auto old = before.find(item.id_);
            if (old == before.end() || item != *old->second)
                update.upsert_.push_back(item);
            if (old != before.end())
                before.erase(old);
            if (!reorder && (*previous)[index].id_ != item.id_)
                reorder = true;
            ++index;
        }
        for (const auto& [id, item] : before)
            update.removed_.emplace_back(id);
        if (reorder)
        {
            auto& order = update.order_.emplace();
            for (const auto& item : current)
                order.emplace_back(item.id_);
        }
        return update;
    }

    struct TaskListObserver::Impl : std::enable_shared_from_this<Impl>
    {
            struct Group
            {
                    std::vector<std::weak_ptr<Subscription>> listeners_;
                    SharedTaskView view_;
                    Clock::time_point sample_{}, sent_{};
                    bool active_{};
            };

            asio::any_io_executor registry_;
            asio::steady_timer timer_;
            std::function<TaskView(std::int64_t)> read_;
            std::map<std::int64_t, Group> groups_;
            std::atomic_size_t count_{};

            Impl(asio::any_io_executor registry, std::function<TaskView(std::int64_t)> read)
                : registry_(std::move(registry)), timer_(registry_), read_(std::move(read))
            {
            }

            void sample(std::int64_t owner, Group& group)
            {
                auto items = read_(owner);
                group.sample_ = Clock::now();
                if (group.view_ && *group.view_ == items && group.sample_ - group.sent_ < heartbeat)
                    return;
                group.active_ = std::ranges::any_of(items,
                                                    [](const auto& task)
                                                    {
                                                        using enum TaskState;
                                                        return task.state_ == queued ||
                                                               task.state_ == running ||
                                                               task.state_ == stopping;
                                                    });
                group.view_ = std::make_shared<TaskView>(std::move(items));
                group.sent_ = group.sample_;
                for (const auto& weak : group.listeners_)
                    if (auto client = weak.lock())
                        client->publish(group.view_);
            }

            void tick()
            {
                if (groups_.empty())
                    return;
                timer_.expires_after(interval);
                timer_.async_wait(
                    [weak = weak_from_this()](boost::system::error_code ec)
                    {
                        if (ec)
                            return;
                        if (auto self = weak.lock())
                        {
                            for (auto& [owner, group] : self->groups_)
                                if (group.active_ || Clock::now() - group.sent_ >= heartbeat)
                                    self->sample(owner, group);
                            self->tick();
                        }
                    });
            }

            void remove(std::int64_t owner)
            {
                --count_;
                auto it = groups_.find(owner);
                if (it == groups_.end())
                    return;
                std::erase_if(it->second.listeners_,
                              [](const auto& weak)
                              {
                                  auto client = weak.lock();
                                  return !client || client->detached_.load();
                              });
                if (it->second.listeners_.empty())
                    groups_.erase(it);
                if (groups_.empty())
                    timer_.cancel();
            }

            bool add(std::int64_t owner, const std::shared_ptr<Subscription>& client)
            {
                if (count_ >= per_server)
                    return false;
                const bool first = groups_.empty();
                auto& group = groups_[owner];
                if (group.listeners_.size() >= per_owner)
                    return false;
                client->release_ = [weak = weak_from_this(), owner]
                {
                    if (auto self = weak.lock())
                        asio::post(self->registry_, [self, owner] { self->remove(owner); });
                };
                ++count_;
                if (first)
                    tick();
                sample(owner, group);
                group.listeners_.emplace_back(client);
                client->publish(group.view_);
                return true;
            }
    };

    TaskListObserver::TaskListObserver(asio::any_io_executor registry,
                                       std::function<TaskView(std::int64_t)> read)
        : impl_(std::make_shared<Impl>(std::move(registry), std::move(read)))
    {
    }

    auto TaskListObserver::subscribe(std::int64_t owner)
        -> cobalt::task<std::shared_ptr<TaskSubscription>>
    {
        auto client = std::make_shared<Subscription>(co_await cobalt::this_coro::executor);
        auto attach = [&] { return impl_->add(owner, client); };
        if (!(co_await asio::post(std::move(attach), impl_->registry_, cobalt::use_op)))
            co_return nullptr;
        co_return client;
    }

    void TaskListObserver::changed(std::optional<std::int64_t> owner)
    {
        if (!impl_->count_)
            return;
        asio::post(impl_->registry_,
                   [self = impl_, owner]
                   {
                       for (auto& [id, group] : self->groups_)
                           if (!owner || *owner == id)
                               self->sample(id, group);
                   });
    }
} // namespace netdisk::service::transfer
