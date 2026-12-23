#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"

#include <algorithm>
#include <stdexcept>

namespace netdisk::utils::ssl
{
    void validateHelloLimit(std::size_t limit)
    {
        if (limit && (limit < 64 || limit > 16384))
            throw std::invalid_argument("TLS hello record bytes must be 0 or 64-16384");
    }

    auto HelloRecords::feed(std::span<const std::uint8_t> bytes) -> std::vector<std::uint8_t>
    {
        std::vector<std::uint8_t> out;
        while (active() && !bytes.empty())
        {
            auto take = [&](std::size_t total)
            {
                auto count = std::min(bytes.size(), total - pending_.size());
                pending_.append_range(bytes.first(count));
                bytes = bytes.subspan(count);
                return pending_.size() == total;
            };
            if (pending_.size() < 5 && !take(5))
                break;
            const auto& header = pending_;
            const std::size_t n = header[3] * 256u + header[4];
            if (header[0] != 22 || header[1] != 3 || (header[2] != 1 && header[2] != 3) || !n ||
                n > 16384)
                throw std::runtime_error("TLS_HELLO_RECORD_FAILED");
            if (!take(5 + n))
                break;
            if (!remaining_)
            {
                if (n < 4 || header[5] != 1)
                    throw std::runtime_error("TLS_HELLO_RECORD_FAILED");
                remaining_ = 4u + header[6] * 65536u + header[7] * 256u + header[8];
            }
            if (n > remaining_)
                throw std::runtime_error("TLS_HELLO_RECORD_FAILED");
            auto payload = std::span(pending_).subspan(5);
            while (!payload.empty())
            {
                auto block = payload.first(std::min(limit_, payload.size()));
                out.insert(out.end(), {header[0], header[1], header[2],
                                       static_cast<std::uint8_t>(block.size() >> 8),
                                       static_cast<std::uint8_t>(block.size())});
                out.append_range(block);
                payload = payload.subspan(block.size());
            }
            remaining_ -= n;
            pending_.clear();
            if (!remaining_)
                limit_ = 0;
        }
        out.append_range(bytes);
        return out;
    }
} // namespace netdisk::utils::ssl
