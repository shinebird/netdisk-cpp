#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    // One asynchronous producer and one blocking archive reader per transfer.
    class ArchiveBuffer
    {
        public:
            explicit ArchiveBuffer(const boost::cobalt::executor& executor) : writable_(executor, 1)
            {
            }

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
                        writer_waiting_ = true;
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
                    if (!std::exchange(writer_waiting_, false))
                    {
                        return;
                    }
                }
                writable_.try_send(boost::system::error_code{}, true);
            }

        private:
            std::array<char, 256U * 1024U> storage_{};
            std::size_t head_{};
            std::size_t size_{};
            std::mutex mutex_;
            std::condition_variable readable_;
            boost::asio::experimental::concurrent_channel<void(boost::system::error_code, bool)>
                writable_;
            bool writer_waiting_{};
            bool writer_done_{};
            bool reader_done_{};
    };

} // namespace netdisk::service::transfer
