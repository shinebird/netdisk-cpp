#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    // One asynchronous producer and one blocking archive reader per transfer.
    class ArchiveBuffer
    {
        public:
            static constexpr std::size_t default_capacity = 2U * 1024U * 1024U;

            explicit ArchiveBuffer(const boost::cobalt::executor& executor,
                                   std::size_t capacity = default_capacity)
                : storage_(capacity), writable_(executor, 1)
            {
                if (capacity == 0U)
                    throw std::invalid_argument("Archive buffer capacity must be positive");
            }

            auto capacity() const noexcept -> std::size_t { return storage_.size(); }

            auto write(std::span<const char> bytes) -> boost::cobalt::task<bool>
            {
                if (bytes.size() > storage_.size())
                    throw std::length_error("Archive block exceeds buffer capacity");
                for (;;)
                {
                    {
                        std::scoped_lock lock(mutex_);
                        if (reader_done_)
                        {
                            co_return false;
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
                        writer_need_ = bytes.size();
                    }
                    co_await writable_.async_receive(boost::cobalt::use_op);
                }
                readable_.notify_one();
                co_return true;
            }

            auto read(std::span<char> out) -> std::size_t
            {
                std::unique_lock lock(mutex_);
                readable_.wait(lock, [&]() -> bool { return size_ != 0 || writer_done_; });
                const auto count = std::min({out.size(), size_, storage_.size() - head_});
                std::ranges::copy(std::span(storage_).subspan(head_, count), out.begin());
                head_ = (head_ + count) % storage_.size();
                size_ -= count;
                const bool wake = writer_need_ != 0U && storage_.size() - size_ >= writer_need_;
                if (wake)
                    writer_need_ = 0U;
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

            void cancel()
            {
                finishWriting();
                finishReading();
            }

            void finishReading()
            {
                {
                    std::scoped_lock lock(mutex_);
                    reader_done_ = true;
                    if (std::exchange(writer_need_, 0U) == 0U)
                    {
                        return;
                    }
                }
                writable_.try_send(boost::system::error_code{}, true);
            }

        private:
            std::vector<char> storage_;
            std::size_t head_{};
            std::size_t size_{};
            std::mutex mutex_;
            std::condition_variable readable_;
            boost::asio::experimental::concurrent_channel<void(boost::system::error_code, bool)>
                writable_;
            std::size_t writer_need_{};
            bool writer_done_{};
            bool reader_done_{};
    };

} // namespace netdisk::service::transfer
