#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/utils/RandomId.hpp"

#include <atomic>
#include <utility>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/lockfree/spsc_queue.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace
    {
        constexpr auto reconnect_grace = std::chrono::minutes(2);
        constexpr auto javascript_id_mask = (std::uint64_t{1} << 53) - 1;
        constexpr std::size_t receipt_capacity = 256;
    } // namespace

    struct BatchUploadReceipts::Subscription
    {
            std::shared_ptr<Subscriber> subscriber_;
            Id owner_{};
            Clock::time_point expires_;
            std::uint64_t last_generation_{};
            // Workers read this single value. Zero means that receipts are being discarded.
            std::atomic_uint64_t generation_;

            void bind(std::shared_ptr<Subscriber> subscriber)
            {
                subscriber_ = std::move(subscriber);
                generation_.store(++last_generation_);
            }

            void disconnect()
            {
                generation_.store(0);
                subscriber_.reset();
                expires_ = Clock::now() + reconnect_grace;
            }

            static auto expired(const std::shared_ptr<Subscription>& state, Clock::time_point now)
                -> bool
            {
                return !state->subscriber_ && state.use_count() == 1 && state->expires_ <= now;
            }
    };

    // Each upload has one producer. A new binding gets its own queue so it cannot inherit
    // either pending receipts or overflow from a previous WebSocket connection.
    struct BatchUploadReceipts::PendingReceipts : std::enable_shared_from_this<PendingReceipts>
    {
            PendingReceipts(asio::any_io_executor strand,
                            std::shared_ptr<Subscription> subscription, Id session_id,
                            std::uint64_t generation)
                : generation_(generation), strand_(std::move(strand)),
                  subscription_(std::move(subscription)), id_(session_id)
            {
            }

            const std::uint64_t generation_;

            void push(Id ordinal)
            {
                if (!pending_.push(ordinal))
                {
                    overflow_.store(true);
                }
                if (!scheduled_.exchange(true))
                {
                    asio::post(strand_, [self = shared_from_this()]() -> void { self->drain(); });
                }
            }

        private:
            void drain()
            {
                // Take ownership of all prior pushes. A later push may schedule one further drain.
                static_cast<void>(scheduled_.exchange(false));
                if (subscription_->generation_.load() != generation_)
                {
                    return;
                }
                if (overflow_.load())
                {
                    subscription_->subscriber_->close();
                    subscription_->disconnect();
                    return;
                }
                const auto count = pending_.read_available();
                for (std::size_t i = 0; i < count; ++i)
                {
                    const auto ordinal = pending_.front();
                    static_cast<void>(pending_.pop());
                    subscription_->subscriber_->publish(id_, ordinal);
                }
            }

            asio::any_io_executor strand_;
            std::shared_ptr<Subscription> subscription_;
            Id id_;
            boost::lockfree::spsc_queue<Id, boost::lockfree::capacity<receipt_capacity>> pending_;
            std::atomic_bool scheduled_;
            std::atomic_bool overflow_;
    };

    BatchUploadReceipts::BatchUploadReceipts(const asio::any_io_executor& executor)
        : strand_(asio::make_strand(executor))
    {
    }

    auto BatchUploadReceipts::attach(Id owner, std::shared_ptr<Subscriber> subscriber)
        -> cobalt::task<Id>
    {
        co_return co_await asio::co_spawn(
            strand_,
            [this, owner, subscriber = std::move(subscriber)]() -> asio::awaitable<Id>
            {
                const auto now = Clock::now();
                if (now >= next_cleanup_)
                {
                    std::erase_if(subscriptions_, [now](const auto& item) -> bool
                                  { return Subscription::expired(item.second, now); });
                    next_cleanup_ = now + reconnect_grace;
                }
                auto id = utils::randomId(javascript_id_mask);
                while (subscriptions_.contains(id))
                {
                    id = utils::randomId(javascript_id_mask);
                }
                auto state = std::make_shared<Subscription>();
                state->owner_ = owner;
                subscriptions_.emplace(id, state);
                state->bind(subscriber);
                subscriber->session_id_ = id;
                co_return id;
            },
            cobalt::use_op);
    }

    void BatchUploadReceipts::detach(std::shared_ptr<Subscriber> subscriber)
    {
        // The WebSocket scope guard can also run during cancellation or exception unwinding.
        asio::post(strand_,
                   [self = shared_from_this(), subscriber = std::move(subscriber)]
                   {
                       const auto found = self->subscriptions_.find(subscriber->session_id_);
                       if (found != self->subscriptions_.end() &&
                           found->second->subscriber_ == subscriber)
                       {
                           found->second->disconnect();
                       }
                   });
    }

    auto BatchUploadReceipts::resume(std::shared_ptr<Subscriber> subscriber, Id previous)
        -> cobalt::task<void>
    {
        co_await asio::co_spawn(
            strand_,
            [this, subscriber = std::move(subscriber), previous]() -> asio::awaitable<void>
            {
                const auto old = subscriptions_.find(previous);
                const auto current = subscriptions_.find(subscriber->session_id_);
                if (current == old || old == subscriptions_.end() ||
                    current == subscriptions_.end() ||
                    old->second->owner_ != current->second->owner_ ||
                    current->second->subscriber_ != subscriber ||
                    Subscription::expired(old->second, Clock::now()))
                {
                    co_return;
                }
                if (old->second->subscriber_)
                {
                    old->second->subscriber_->close();
                }
                current->second->disconnect();
                old->second->bind(subscriber);
                subscriber->session_id_ = previous;
            },
            cobalt::use_op);
    }

    auto BatchUploadReceipts::publish(Id owner, Id session_id, Id ordinal) -> cobalt::task<void>
    {
        co_await asio::co_spawn(strand_,
                                [this, owner, session_id, ordinal]() -> asio::awaitable<void>
                                {
                                    const auto found = subscriptions_.find(session_id);
                                    if (found != subscriptions_.end() &&
                                        found->second->owner_ == owner &&
                                        found->second->subscriber_)
                                    {
                                        found->second->subscriber_->publish(session_id, ordinal);
                                    }
                                    co_return;
                                },
                                cobalt::use_op);
    }

    auto BatchUploadReceipts::fileStarted(Id owner, Id session_id)
        -> cobalt::task<utils::compression::FileStarted>
    {
        co_return co_await asio::co_spawn(
            strand_,
            [this, owner, session_id]() -> asio::awaitable<utils::compression::FileStarted>
            {
                const auto found = subscriptions_.find(session_id);
                if (found == subscriptions_.end() || found->second->owner_ != owner ||
                    Subscription::expired(found->second, Clock::now()))
                {
                    co_return utils::compression::FileStarted{};
                }
                // An active upload keeps its logical session recoverable after a disconnect.
                co_return [strand = strand_, state = found->second, session_id, ordinal = Id{},
                           pending = std::shared_ptr<PendingReceipts>{}]() mutable
                {
                    ++ordinal;
                    const auto generation = state->generation_.load();
                    if (generation == 0)
                    {
                        return;
                    }
                    if (!pending || pending->generation_ != generation)
                    {
                        pending = std::make_shared<PendingReceipts>(strand, state, session_id,
                                                                    generation);
                    }
                    pending->push(ordinal);
                };
            },
            cobalt::use_op);
    }
} // namespace netdisk::service::http
