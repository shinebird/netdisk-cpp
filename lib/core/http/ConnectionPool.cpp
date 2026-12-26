#include "netdisk-cpp/core/http/ConnectionPool.hpp"

#include <chrono>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <boost/asio/execution_context.hpp>

namespace netdisk::core::http
{
    namespace
    {
        constexpr std::size_t max_idle_per_key = 8;
        constexpr std::size_t max_idle_total = 32;
        constexpr auto idle_ttl = std::chrono::seconds(30);

        void combineHash(std::size_t& seed, std::size_t value) noexcept
        {
            seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        }

        class PoolService final : public boost::asio::execution_context::service
        {
                struct Entry
                {
                        std::shared_ptr<utils::ssl::ClientTLS::Stream> stream_;
                        std::chrono::steady_clock::time_point idle_since_;
                };

                std::mutex mu_;
                std::unordered_map<PoolKey, std::deque<Entry>, PoolKeyHash> buckets_;
                std::size_t total_{};

                void pruneLocked(std::chrono::steady_clock::time_point now)
                {
                    for (auto it = buckets_.begin(); it != buckets_.end();)
                    {
                        auto& list = it->second;
                        while (!list.empty())
                        {
                            const auto& front = list.front();
                            if (now - front.idle_since_ >= idle_ttl || !front.stream_ ||
                                !front.stream_->next_layer().is_open())
                            {
                                list.pop_front();
                                --total_;
                            }
                            else
                            {
                                break;
                            }
                        }
                        if (list.empty())
                            it = buckets_.erase(it);
                        else
                            ++it;
                    }
                }

                void evictOldestLocked()
                {
                    auto oldest_bucket = buckets_.end();
                    std::chrono::steady_clock::time_point oldest_time{};
                    for (auto it = buckets_.begin(); it != buckets_.end(); ++it)
                    {
                        if (it->second.empty())
                            continue;
                        const auto ts = it->second.front().idle_since_;
                        if (oldest_bucket == buckets_.end() || ts < oldest_time)
                        {
                            oldest_bucket = it;
                            oldest_time = ts;
                        }
                    }
                    if (oldest_bucket != buckets_.end())
                    {
                        oldest_bucket->second.pop_front();
                        --total_;
                        if (oldest_bucket->second.empty())
                            buckets_.erase(oldest_bucket);
                    }
                }

            public:
                static inline boost::asio::execution_context::id id;

                explicit PoolService(boost::asio::execution_context& ctx)
                    : boost::asio::execution_context::service(ctx)
                {
                }

                void shutdown() noexcept override
                {
                    std::unordered_map<PoolKey, std::deque<Entry>, PoolKeyHash> dropped;
                    {
                        std::lock_guard lock(mu_);
                        dropped = std::move(buckets_);
                        total_ = 0;
                    }
                    // Close idle sockets before the owning execution_context tears down.
                    dropped.clear();
                }

                auto take(const boost::cobalt::executor& executor, const PoolKey& key)
                    -> std::shared_ptr<utils::ssl::ClientTLS::Stream>
                {
                    const auto now = std::chrono::steady_clock::now();
                    std::lock_guard lock(mu_);
                    pruneLocked(now);
                    auto it = buckets_.find(key);
                    if (it == buckets_.end())
                        return {};
                    auto& list = it->second;
                    std::shared_ptr<utils::ssl::ClientTLS::Stream> result;
                    while (!list.empty())
                    {
                        auto entry = std::move(list.back());
                        list.pop_back();
                        --total_;
                        if (entry.stream_ && entry.stream_->next_layer().is_open() &&
                            entry.stream_->get_executor() == executor)
                        {
                            result = std::move(entry.stream_);
                            break;
                        }
                    }
                    if (list.empty())
                        buckets_.erase(it);
                    return result;
                }

                void put(const boost::cobalt::executor& executor, PoolKey key,
                         std::shared_ptr<utils::ssl::ClientTLS::Stream> stream)
                {
                    if (!stream || !stream->next_layer().is_open() ||
                        stream->get_executor() != executor)
                        return;
                    const auto now = std::chrono::steady_clock::now();
                    std::lock_guard lock(mu_);
                    pruneLocked(now);
                    if (auto it = buckets_.find(key); it != buckets_.end())
                    {
                        while (it->second.size() >= max_idle_per_key)
                        {
                            it->second.pop_front();
                            --total_;
                        }
                    }
                    while (total_ >= max_idle_total)
                        evictOldestLocked();
                    buckets_[std::move(key)].push_back({std::move(stream), now});
                    ++total_;
                }
        };
    } // namespace

    auto PoolKeyHash::operator()(const PoolKey& key) const noexcept -> std::size_t
    {
        std::size_t seed = 0;
        combineHash(seed, std::hash<std::string>{}(key.authority_));
        combineHash(seed, std::hash<std::string>{}(key.outbound_));
        combineHash(seed, std::hash<std::string>{}(key.trust_pem_));
        combineHash(seed, std::hash<std::size_t>{}(key.tls_input_bytes_));
        combineHash(seed, std::hash<std::size_t>{}(key.tls_output_bytes_));
        return seed;
    }

    auto ConnectionPool::take(const boost::cobalt::executor& executor, const PoolKey& key)
        -> std::shared_ptr<utils::ssl::ClientTLS::Stream>
    {
        if (!executor)
            return {};
        return boost::asio::use_service<PoolService>(executor.context()).take(executor, key);
    }

    void ConnectionPool::put(const boost::cobalt::executor& executor, PoolKey key,
                             std::shared_ptr<utils::ssl::ClientTLS::Stream> stream)
    {
        if (!executor || !stream)
            return;
        boost::asio::use_service<PoolService>(executor.context())
            .put(executor, std::move(key), std::move(stream));
    }
} // namespace netdisk::core::http
