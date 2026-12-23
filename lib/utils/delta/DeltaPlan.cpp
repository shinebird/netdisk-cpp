#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/delta/RollingChecksum.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace netdisk::utils::delta
{
    namespace
    {
        void require(bool ok)
        {
            if (!ok)
                throw std::invalid_argument("INVALID_DELTA_PLAN");
        }
        void check(std::stop_token stop)
        {
            if (stop.stop_requested())
                throw std::runtime_error("Delta cancelled");
        }
        void append(std::string& bytes, std::uint64_t value, int count)
        {
            while (count)
                bytes.push_back(static_cast<char>(value >> (8 * --count)));
        }
        auto number(std::string_view bytes) -> std::uint64_t
        {
            std::uint64_t value{};
            for (unsigned char x : bytes)
                value = (value << 8) | x;
            return value;
        }
        auto digest(std::string_view bytes) -> std::string
        {
            Sha256 h;
            h.add(bytes);
            return h.digest();
        }
        void readBytes(std::FILE* file, char* data, std::size_t n)
        {
            if (std::fread(data, 1, n, file) != n)
                throw std::runtime_error("DELTA_READ_FAILED");
        }
        constexpr auto literal_offset = std::numeric_limits<std::uint64_t>::max();
    } // namespace
    void seek(std::FILE* file, std::uint64_t offset)
    {
#ifdef _WIN32
        if (_fseeki64(file, static_cast<std::int64_t>(offset), SEEK_SET))
#else
        if (fseeko(file, static_cast<off_t>(offset), SEEK_SET))
#endif
            throw std::runtime_error("DELTA_SEEK_FAILED");
    }
    auto blockSize(std::uint64_t size) -> std::size_t
    {
        require(size && size <= max_size);
        std::size_t n = 65536;
        while (size > 65536ULL * n)
            n *= 2;
        return n;
    }
    auto signatures(std::FILE* file, std::uint64_t size, std::size_t first, std::stop_token stop)
        -> std::string
    {
        auto block = blockSize(size);
        require(first <= (size - 1) / block);
        auto offset = first * block;
        seek(file, offset);
        std::string data(block, 0), out;
        out.reserve(page_blocks * signature_bytes);
        for (std::size_t i = 0; i < page_blocks && offset < size; ++i)
        {
            check(stop);
            auto n = std::min<std::uint64_t>(block, size - offset);
            readBytes(file, data.data(), n);
            std::string_view piece(data.data(), n);
            RollingChecksum weak;
            weak.reset(piece);
            append(out, weak.value(), 4);
            out += digest(piece);
            offset += n;
        }
        return out;
    }
    auto DeltaPlan::encode() const -> std::string
    {
        std::string result = digest_;
        for (auto& op : ops_)
        {
            append(result, op.copy_ ? op.offset_ : literal_offset, 8);
            append(result, op.length_, 8);
        }
        return result;
    }
    auto DeltaPlan::beneficial() const -> bool
    {
        return blocks_ && literal_ +
                                  ((base_size_ - 1) / blockSize(base_size_) + 1) * signature_bytes +
                                  32 + ops_.size() * 16 <=
                              size_ - size_ / 10;
    }
    auto decode(std::string_view data, std::uint64_t base, std::uint64_t size) -> DeltaPlan
    {
        auto block = blockSize(base);
        require(size && size <= max_size && data.size() > 32 &&
                data.size() <= 32 + 16 * max_instructions && data.size() % 16 == 0);
        DeltaPlan plan{base, size, 0, 0, std::string(data.substr(0, 32))};
        plan.ops_.reserve((data.size() - 32) / 16);
        std::uint64_t at{};
        for (data.remove_prefix(32); !data.empty(); data.remove_prefix(16))
        {
            auto offset = number(data.substr(0, 8)), n = number(data.substr(8, 8));
            require(n && n <= size - at);
            if (offset == literal_offset)
            {
                plan.literal_ += n;
                plan.ops_.push_back({false, at, n});
            }
            else
            {
                require(offset < base && n <= base - offset && offset % block == 0 &&
                        (n % block == 0 || n == base - offset));
                plan.blocks_ += (n - 1) / block + 1;
                plan.ops_.push_back({true, offset, n});
            }
            at += n;
        }
        require(at == size && plan.beneficial());
        return plan;
    }
    auto match(std::FILE* file, std::uint64_t size, std::uint64_t base, std::string_view sig,
               std::stop_token stop, std::string* reason, std::uint64_t* scanned) -> DeltaPlan
    {
        auto block = blockSize(base);
        require(size && size <= max_size &&
                sig.size() == ((base - 1) / block + 1) * signature_bytes);
        using Key = std::tuple<std::uint32_t, std::string_view, std::uint64_t>;
        std::vector<Key> index;
        std::array<bool, 65536> present{};
        auto full = base / block;
        index.reserve(full);
        for (std::size_t i = 0; i < full; ++i)
        {
            auto key = static_cast<std::uint32_t>(number(sig.substr(i * signature_bytes, 4)));
            present[key & 65535u] = true;
            index.emplace_back(key, sig.substr(i * signature_bytes + 4, 32), i * block);
        }
        std::sort(index.begin(), index.end());
        DeltaPlan plan{base, size};
        std::uint64_t at{}, pending{}, loaded{}, hashed{};
        std::string data(block * 2, 0);
        std::size_t pos{}, end{};
        Sha256 hash;
        RollingChecksum roll;
        bool reset = true;
        auto emit = [&](bool copy, std::uint64_t from, std::uint64_t n)
        {
            if (!n)
                return;
            if (!copy)
                plan.literal_ += n;
            if (copy && !plan.ops_.empty())
            {
                auto& prev = plan.ops_.back();
                if (prev.copy_ && prev.offset_ + prev.length_ == from)
                {
                    prev.length_ += n;
                    return;
                }
            }
            plan.ops_.push_back({copy, from, n});
        };
        seek(file, 0);
        while (at < size)
        {
            if ((at & 4095) == 0 || reset)
                check(stop);
            if (end - pos <= block && loaded < size)
            {
                std::move(data.begin() + pos, data.begin() + end, data.begin());
                end -= pos;
                pos = 0;
                auto n = std::min<std::uint64_t>(size - loaded, data.size() - end);
                readBytes(file, data.data() + end, n);
                hash.add({data.data() + end, n});
                end += n;
                loaded += n;
                if (scanned)
                    *scanned = loaded;
            }
            auto n = std::min<std::uint64_t>(block, size - at);
            std::string_view window(data.data() + pos, n);
            auto from = base;
            if (n < block)
            {
                auto tail = base % block;
                if (tail && n >= tail &&
                    digest(window.substr(n - tail)) == sig.substr(sig.size() - 32))
                {
                    at += n - tail;
                    from = base - tail;
                    n = tail;
                }
                else
                    break;
            }
            else
            {
                if (reset)
                    roll.reset(window);
                auto weak = roll.value();
                if (present[weak & 65535u])
                {
                    auto first = std::lower_bound(index.begin(), index.end(), Key{weak, {}, 0});
                    if (first != index.end() && std::get<0>(*first) == weak)
                    {
                        hashed += n;
                        if (hashed > size * 4)
                        {
                            if (reason)
                                *reason = "MATCHING_BUDGET";
                            return {};
                        }
                        auto strong = digest(window);
                        auto preferred = plan.ops_.empty()
                                             ? 0
                                             : plan.ops_.back().offset_ + plan.ops_.back().length_;
                        auto it =
                            std::lower_bound(first, index.end(), Key{weak, strong, preferred});
                        if (it == index.end() || std::get<0>(*it) != weak ||
                            std::get<1>(*it) != strong)
                            it = std::lower_bound(first, index.end(), Key{weak, strong, 0});
                        if (it != index.end() && std::get<0>(*it) == weak &&
                            std::get<1>(*it) == strong)
                            from = std::get<2>(*it);
                    }
                }
            }
            if (from != base)
            {
                emit(false, pending, at - pending);
                emit(true, from, n);
                if (plan.ops_.size() > max_instructions)
                {
                    if (reason)
                        *reason = "INSTRUCTION_LIMIT";
                    return {};
                }
                ++plan.blocks_;
                at += n;
                pos += n;
                pending = at;
                reset = true;
            }
            else
            {
                if (at + n < size)
                    roll.slide(data[pos], data[pos + n]);
                reset = false;
                ++pos;
                ++at;
            }
        }
        emit(false, pending, size - pending);
        if (plan.ops_.size() > max_instructions || !plan.beneficial())
        {
            if (reason)
                *reason = plan.ops_.size() > max_instructions ? "INSTRUCTION_LIMIT"
                                                              : "INSUFFICIENT_SAVINGS";
            return {};
        }
        plan.digest_ = hash.digest();
        return plan;
    }
} // namespace netdisk::utils::delta
