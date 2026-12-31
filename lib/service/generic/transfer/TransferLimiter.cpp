#include "netdisk-cpp/service/generic/transfer/TransferLimiter.hpp"

#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"

#include <algorithm>
#include <cassert>
#include <deque>
#include <map>
#include <stdexcept>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/this_coro.hpp>

namespace netdisk::service::transfer
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace pacing
    {
        using Clock = TokenBucket::Clock;
        struct Stream
        {
                std::shared_ptr<State> state_;
                std::int64_t owner_;
                std::shared_ptr<RatePolicy> policy_;
                TokenBucket bucket_;
                std::uint64_t turn_{};
        };
        struct Pending
        {
                asio::experimental::concurrent_channel<void(boost::system::error_code, std::size_t)>
                    ready_;
                std::shared_ptr<Stream> stream_;
                std::size_t requested_;
                std::atomic_bool cancelled_{};
                Clock::time_point since_ = Clock::now();
                Pending(asio::any_io_executor ex, std::shared_ptr<Stream> stream, std::size_t n)
                    : ready_(ex, 1), stream_(std::move(stream)), requested_(n)
                {
                }
        };
        struct Account
        {
                TokenBucket bucket_;
                std::uint64_t turn_{};
                Clock::time_point used_{};
        };
        struct State : std::enable_shared_from_this<State>
        {
                asio::strand<asio::any_io_executor> strand_;
                asio::steady_timer timer_;
                std::atomic_uint64_t rate_, per_user_;
                std::stop_token stop_;
                TokenBucket total_;
                std::map<std::int64_t, Account> users_;
                std::deque<std::shared_ptr<Pending>> pending_;
                std::uint64_t turn_{};
                bool armed_{};
                Clock::time_point clean_{};

                State(asio::any_io_executor ex, std::uint64_t rate, std::uint64_t user,
                      std::stop_token stop)
                    : strand_(asio::make_strand(ex)), timer_(strand_), rate_(rate), per_user_(user),
                      stop_(stop)
                {
                }
                // Only the scheduling strand touches buckets. No connection strand is held while
                // waiting.
                void pump()
                {
                    using namespace std::chrono_literals;
                    auto now = Clock::now();
                    const auto rate = rate_.load(), user = per_user_.load();
                    total_.refill(rate, now);
                    if (now >= clean_)
                    {
                        std::erase_if(users_,
                                      [&](const auto& u) { return now - u.second.used_ > 2s; });
                        clean_ = now + 1s;
                    }
                    while (!pending_.empty())
                    {
                        auto best = pending_.end();
                        std::size_t grant{};
                        std::pair<std::uint64_t, std::uint64_t> first{UINT64_MAX, UINT64_MAX};
                        for (auto i = pending_.begin(); i != pending_.end(); ++i)
                        {
                            auto& request = **i;
                            if (request.cancelled_ || stop_.stop_requested())
                            {
                                best = i;
                                grant = 0;
                                break;
                            }
                            auto& flow = *request.stream_;
                            auto& account = users_[flow.owner_];
                            account.used_ = now;
                            account.bucket_.refill(user, now);
                            auto task = flow.policy_ ? flow.policy_->rate_.load() : 0;
                            flow.bucket_.refill(task, now);
                            auto limit =
                                std::min({rate ? rate : UINT64_MAX, user ? user : UINT64_MAX,
                                          task ? task : UINT64_MAX});
                            if (flow.policy_)
                                flow.policy_->ceiling_ = limit == UINT64_MAX ? 0 : limit;
                            // Small quanta keep the shared budget rotating across ready users and
                            // streams.
                            auto quantum = std::clamp<std::uint64_t>(limit / 50, 1, 1048576);
                            auto amount = std::min<std::uint64_t>(request.requested_, quantum);
                            auto available =
                                std::min({total_.available(), account.bucket_.available(),
                                          flow.bucket_.available()});
                            if (available < amount)
                                continue;
                            auto order = std::pair(account.turn_, flow.turn_);
                            if (order < first)
                            {
                                best = i;
                                first = order;
                                grant = amount;
                            }
                        }
                        if (best == pending_.end())
                            break;
                        auto item = std::move(*best);
                        pending_.erase(best);
                        auto& flow = *item->stream_;
                        if (grant)
                        {
                            auto& account = users_.at(flow.owner_);
                            total_.charge(grant);
                            account.bucket_.charge(grant);
                            flow.bucket_.charge(grant);
                            account.turn_ = flow.turn_ = ++turn_;
                        }
                        if (auto& p = flow.policy_)
                        {
                            p->wait_ms_ += std::chrono::duration_cast<std::chrono::milliseconds>(
                                               now - item->since_)
                                               .count();
                            // Grants and cancellations both retire exactly one queued request.
                            [[maybe_unused]] const auto previous =
                                p->pending_.fetch_sub(1, std::memory_order_relaxed);
                            assert(previous != 0);
                        }
                        item->ready_.try_send(boost::system::error_code{}, grant);
                    }
                    if (!pending_.empty() && !armed_)
                    {
                        armed_ = true;
                        timer_.expires_after(10ms);
                        timer_.async_wait(
                            [self = shared_from_this()](boost::system::error_code ec)
                            {
                                self->armed_ = false;
                                if (!ec)
                                    self->pump();
                            });
                    }
                }
        };
        void refund(std::shared_ptr<Stream> stream, std::size_t n)
        {
            if (!stream || !n)
                return;
            auto state = stream->state_;
            asio::post(state->strand_,
                       [state, stream = std::move(stream), n]
                       {
                           state->total_.refund(n);
                           if (auto i = state->users_.find(stream->owner_);
                               i != state->users_.end())
                               i->second.bucket_.refund(n);
                           stream->bucket_.refund(n);
                           state->pump();
                       });
        }
    } // namespace pacing
    RateGrant::RateGrant(std::shared_ptr<pacing::Stream> stream, std::size_t size)
        : stream_(std::move(stream)), size_(size)
    {
    }
    RateGrant::~RateGrant() { pacing::refund(std::move(stream_), size_); }
    void RateGrant::commit(std::size_t n)
    {
        if (n > size_)
            throw std::logic_error("Exceeded transfer grant");
        pacing::refund(std::move(stream_), size_ - n);
        size_ = 0;
    }
    auto TransferFlow::effectiveLimit() const -> std::uint64_t
    {
        if (!stream_)
            return 0ULL;
        const auto global = stream_->state_->rate_.load(), user = stream_->state_->per_user_.load();
        if (!stream_->policy_)
        {
            const auto cap = std::min(global ? global : UINT64_MAX, user ? user : UINT64_MAX);
            return cap == UINT64_MAX ? 0ULL : cap;
        }
        const auto task = stream_->policy_->rate_.load();
        const auto cap = std::min(
            {global ? global : UINT64_MAX, user ? user : UINT64_MAX, task ? task : UINT64_MAX});
        stream_->policy_->ceiling_ = cap == UINT64_MAX ? 0 : cap;
        return cap == UINT64_MAX ? 0ULL : cap;
    }
    auto TransferFlow::limited() const -> bool { return effectiveLimit() != 0ULL; }
    auto TransferFlow::acquire(std::size_t requested, std::stop_token stop) const
        -> cobalt::task<RateGrant>
    {
        if (!requested || !limited())
            co_return RateGrant({}, requested);
        auto state = stream_->state_;
        auto ex = co_await cobalt::this_coro::executor;
        auto pending = std::make_shared<pacing::Pending>(ex, stream_, requested);
        std::stop_callback cancel(stop, [pending] { pending->cancelled_ = true; });
        asio::post(state->strand_,
                   [state, pending]
                   {
                       state->pending_.push_back(pending);
                       if (auto& p = pending->stream_->policy_)
                           p->pending_.fetch_add(1, std::memory_order_relaxed);
                       state->pump();
                   });
        auto [ec, n] = co_await pending->ready_.async_receive(asio::as_tuple(cobalt::use_op));
        if (ec || !n || stop.stop_requested() || state->stop_.stop_requested())
        {
            pending->cancelled_ = true;
            pacing::refund(stream_, n);
            throw boost::system::system_error(asio::error::operation_aborted);
        }
        co_return RateGrant(stream_, n);
    }
    auto TransferFlow::consume(std::size_t bytes, std::stop_token stop) const -> cobalt::task<void>
    {
        while (bytes && limited())
        {
            auto grant = co_await acquire(bytes, stop);
            bytes -= grant.size();
            grant.commit(grant.size());
        }
    }
    TransferLimiter::TransferLimiter(asio::any_io_executor ex, std::uint64_t global,
                                     std::uint64_t user, std::stop_token stop)
        : state_(std::make_shared<pacing::State>(ex, global, user, stop))
    {
    }
    void TransferLimiter::update(std::uint64_t global, std::uint64_t user)
    {
        state_->rate_ = global;
        state_->per_user_ = user;
    }
    auto TransferLimiter::make(std::shared_ptr<void> lease, std::int64_t owner,
                               std::shared_ptr<RatePolicy> policy) const -> TransferFlow
    {
        TransferFlow flow;
        flow.lease_ = std::move(lease);
        flow.stream_ = std::make_shared<pacing::Stream>(state_, owner, std::move(policy));
        return flow;
    }
} // namespace netdisk::service::transfer
