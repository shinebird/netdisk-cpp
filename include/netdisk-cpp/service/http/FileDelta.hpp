#pragma once

#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"

#include <stdexcept>

namespace netdisk::service::http::delta
{
    // Big-endian fields. Signature and instruction arrays occupy the remaining body.
    inline void append(std::string& out, std::uint64_t n)
    {
        for (int shift = 56; shift >= 0; shift -= 8)
            out += static_cast<char>(n >> shift);
    }
    inline auto take(std::string_view& data, std::uint64_t n) -> std::string_view
    {
        if (n > data.size())
            throw std::invalid_argument("Truncated delta message");
        auto s = data.substr(0, n);
        data.remove_prefix(n);
        return s;
    }
    inline auto integer(std::string_view& data) -> std::uint64_t
    {
        std::uint64_t result{};
        for (unsigned char c : take(data, 8))
            result = (result << 8) | c;
        return result;
    }
    inline auto encode(const transfer::FileDeltaQuery& q) -> std::string
    {
        std::string out;
        append(out, q.path_.size());
        out += q.path_;
        append(out, q.version_.size());
        out += q.version_;
        append(out, q.basis_size_);
        out += q.signatures_;
        return out;
    }
    inline auto query(std::string_view in) -> transfer::FileDeltaQuery
    {
        transfer::FileDeltaQuery q;
        q.path_ = take(in, integer(in));
        q.version_ = take(in, integer(in));
        q.basis_size_ = integer(in);
        q.signatures_ = in;
        return q;
    }
    inline auto encode(const transfer::FileDeltaReply& r) -> std::string
    {
        std::string out = r.version_;
        append(out, r.size_);
        return out + r.instructions_;
    }
    inline auto reply(std::string_view in) -> transfer::FileDeltaReply
    {
        transfer::FileDeltaReply r;
        r.version_ = take(in, 64);
        r.size_ = integer(in);
        r.instructions_ = in;
        return r;
    }
} // namespace netdisk::service::http::delta
