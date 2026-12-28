#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

namespace netdisk::core::http3
{
    class ByteRingBuffer
    {
        public:
            static constexpr std::size_t initial_capacity = 64UZ * 1024UZ;

            [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }

            auto append(const std::byte* src, std::size_t len) -> void
            {
                if (len == 0UZ)
                    return;
                ensureCapacity(size_ + len);
                const std::size_t cap = buf_.size();
                const std::size_t mask = cap - 1UZ;
                const std::size_t tail = (head_ + size_) & mask;
                const std::size_t first = std::min(len, cap - tail);
                std::memcpy(buf_.data() + tail, src, first);
                if (first < len)
                    std::memcpy(buf_.data(), src + first, len - first);
                size_ += len;
            }

            auto drain(std::span<std::byte> dst) noexcept -> std::size_t
            {
                if (size_ == 0UZ || dst.empty())
                    return 0UZ;
                const std::size_t take = std::min(size_, dst.size());
                const std::size_t cap = buf_.size();
                const std::size_t first = std::min(take, cap - head_);
                std::memcpy(dst.data(), buf_.data() + head_, first);
                if (first < take)
                    std::memcpy(dst.data() + first, buf_.data(), take - first);
                head_ = (head_ + take) & (cap - 1UZ);
                size_ -= take;
                if (size_ == 0UZ)
                    head_ = 0UZ;
                return take;
            }

        private:
            auto ensureCapacity(std::size_t needed) -> void
            {
                if (needed <= buf_.size())
                    return;
                std::size_t new_cap = buf_.empty() ? initial_capacity : buf_.size();
                while (new_cap < needed)
                    new_cap *= 2UZ;
                std::vector<std::byte> next(new_cap);
                if (size_ > 0UZ)
                {
                    const std::size_t cap = buf_.size();
                    const std::size_t first = std::min(size_, cap - head_);
                    std::memcpy(next.data(), buf_.data() + head_, first);
                    if (first < size_)
                        std::memcpy(next.data() + first, buf_.data(), size_ - first);
                }
                buf_.swap(next);
                head_ = 0UZ;
            }

            std::vector<std::byte> buf_;
            std::size_t head_{0};
            std::size_t size_{0};
    };
} // namespace netdisk::core::http3
