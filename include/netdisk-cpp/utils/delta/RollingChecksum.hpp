#pragma once

#include <cstdint>
#include <string_view>

namespace netdisk::utils::delta
{
    class RollingChecksum
    {
            std::uint32_t a_{}, b_{}, length_{};

        public:
            void reset(std::string_view input) noexcept
            {
                a_ = b_ = 0;
                length_ = static_cast<std::uint32_t>(input.size());
                for (unsigned char x : input)
                {
                    a_ += x;
                    b_ += a_;
                }
            }
            void slide(unsigned char outgoing, unsigned char incoming) noexcept
            {
                a_ += incoming - outgoing;
                b_ += a_ - length_ * outgoing;
            }
            auto value() const noexcept -> std::uint32_t { return (a_ & 65535u) | (b_ << 16); }
    };
} // namespace netdisk::utils::delta
