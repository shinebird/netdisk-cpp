#pragma once

#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_map>

#include <boost/asio/any_io_executor.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::http
{
    class BatchUploadReceipts : public std::enable_shared_from_this<BatchUploadReceipts>
    {
        public:
            using Id = std::int64_t;
            explicit BatchUploadReceipts(const boost::asio::any_io_executor& executor);
            // Called on the receipt strand. The WebSocket writer consumes the mailbox separately.
            class Subscriber
            {
                public:
                    virtual ~Subscriber() = default;
                    Subscriber(const Subscriber&) = delete;
                    auto operator=(const Subscriber&) -> Subscriber& = delete;
                    Subscriber(Subscriber&&) = delete;
                    auto operator=(Subscriber&&) -> Subscriber& = delete;
                    virtual void publish(Id session_id, Id ordinal) = 0;
                    virtual void close() = 0;

                protected:
                    Subscriber() = default;

                private:
                    friend class BatchUploadReceipts;
                    Id session_id_{}; // Accessed only on the receipt strand.
            };

            auto fileStarted(Id owner, Id session_id)
                -> boost::cobalt::task<utils::compression::FileStarted>;
            auto attach(Id owner, std::shared_ptr<Subscriber> subscriber)
                -> boost::cobalt::task<Id>;
            void detach(std::shared_ptr<Subscriber> subscriber);
            auto resume(std::shared_ptr<Subscriber> subscriber, Id previous)
                -> boost::cobalt::task<void>;
            auto publish(Id owner, Id session_id, Id ordinal) -> boost::cobalt::task<void>;

        private:
            struct Subscription;
            struct PendingReceipts;
            using Clock = std::chrono::steady_clock;
            boost::asio::any_io_executor strand_;
            std::unordered_map<Id, std::shared_ptr<Subscription>> subscriptions_;
            Clock::time_point next_cleanup_;
    };
} // namespace netdisk::service::http
