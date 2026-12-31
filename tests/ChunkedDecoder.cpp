#include "netdisk-cpp/core/http/detail/ChunkedDecoder.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

#include <boost/beast/http/error.hpp>
#include <boost/system/error_code.hpp>

namespace
{
    using netdisk::core::http::detail::ChunkedDecoder;

    void require(bool condition, const char* message)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << message << '\n';
            std::exit(1);
        }
    }

    auto decode(std::string_view wire, std::size_t step, std::string& out, std::string& trailer_out,
                std::size_t& trailing_bytes) -> boost::system::error_code
    {
        ChunkedDecoder decoder;
        out.clear();
        trailer_out.clear();
        trailing_bytes = 0;
        std::size_t offset = 0;
        while (offset < wire.size() && !decoder.isDone())
        {
            const auto piece = wire.substr(offset, std::min(step, wire.size() - offset));
            std::size_t pos = 0;
            while (pos < piece.size() && !decoder.isDone())
            {
                const auto res = decoder.consume(piece.substr(pos));
                pos += res.consumed_;
                if (res.error_)
                    return res.error_;
                if (!res.trailer_.empty())
                    trailer_out.append(res.trailer_);
                if (!res.payload_.empty())
                    out.append(res.payload_);
                require(res.consumed_ > 0U, "decoder stalled");
            }
            offset += pos;
        }
        if (!decoder.isDone())
            return boost::beast::http::error::need_more;
        trailing_bytes = wire.size() - offset;
        return {};
    }

    void testValid(std::string_view wire, std::string_view expected,
                   std::string_view expected_trailer = "\r\n", std::size_t expected_trailing = 0)
    {
        for (const std::size_t step : {1UZ, 2UZ, 3UZ, 7UZ, 16UZ, wire.size() + 1UZ})
        {
            std::string out;
            std::string trailer;
            std::size_t trailing = 0;
            const auto ec = decode(wire, step, out, trailer, trailing);
            require(!ec, "expected valid chunked stream");
            require(out == expected, "decoded payload mismatch");
            require(trailer == expected_trailer, "decoded trailer mismatch");
            require(trailing == expected_trailing, "trailing byte count mismatch");
        }
    }

    void testInvalid(std::string_view wire)
    {
        for (const std::size_t step : {1UZ, 5UZ, wire.size() + 1UZ})
        {
            std::string out;
            std::string trailer;
            std::size_t trailing = 0;
            const auto ec = decode(wire, step, out, trailer, trailing);
            require(static_cast<bool>(ec), "expected invalid chunked stream to fail");
        }
    }
} // namespace

auto main() -> int
{
    testValid("0\r\n\r\n", "");
    testValid("0000\r\n\r\n", "");
    testValid("0;last=1\r\n\r\n", "");
    testValid("0 \t ; ext=abc\r\nX-Tail: ok\r\nX-Empty:\r\n\r\n", "",
              "X-Tail: ok\r\nX-Empty:\r\n\r\n");
    testValid("1\r\na\r\n5;ext=abc\r\nhello\r\n0\r\nX-Tail: ok\r\n\r\n", "ahello",
              "X-Tail: ok\r\n\r\n");
    testValid("000A \t;k=v\r\n0123456789\r\n0\r\n\r\n", "0123456789");
    testValid("3\r\nabc\r\n0\r\n\r\nEXTRA", "abc", "\r\n", 5);
    testValid("10\r\n0123456789abcdef\r\n0\r\n\r\n", "0123456789abcdef");

    // Trailing bytes and trailers returned zero-copy in one call must match slice boundaries.
    {
        ChunkedDecoder decoder;
        const std::string wire = "4\r\nWXYZ\r\n0\r\nContent-Digest: sha-256=:abc=:\r\n\r\nEXTRA";
        std::size_t pos = 0;
        const auto r1 = decoder.consume(wire);
        require(!r1.error_ && r1.payload_.empty() && r1.trailer_.empty() && decoder.inBody(),
                "header state");
        pos += r1.consumed_;
        const auto r2 = decoder.consume(std::string_view(wire).substr(pos));
        require(!r2.error_ && r2.payload_ == "WXYZ" && r2.payload_.data() == wire.data() + pos &&
                    r2.trailer_.empty(),
                "zero-copy payload slice");
        pos += r2.consumed_;
        const auto r3 = decoder.consume(std::string_view(wire).substr(pos));
        const std::string_view expected_trailer = "Content-Digest: sha-256=:abc=:\r\n\r\n";
        require(!r3.error_ && decoder.isDone() && r3.trailer_ == expected_trailer &&
                    r3.trailer_.data() == wire.data() + pos + 5U &&
                    wire.size() - (pos + r3.consumed_) == 5U,
                "zero-copy trailer slice");
    }

    // Malformed streams.
    testInvalid("not-size\r\n");
    testInvalid("\r\n");
    testInvalid(" 1\r\na\r\n0\r\n\r\n");
    testInvalid("+1\r\na\r\n0\r\n\r\n");
    testInvalid("1 junk\r\na\r\n0\r\n\r\n");
    testInvalid("1\na\r\n0\r\n\r\n");
    testInvalid("1\r\na\n0\r\n\r\n");
    testInvalid("1\r\naX\n0\r\n\r\n");
    testInvalid("1\r\na\rX0\r\n\r\n");
    testInvalid("10000000000000000\r\n");
    testInvalid("1;bad\x01ext\r\na\r\n0\r\n\r\n");
    testInvalid("1;bad\next\r\na\r\n0\r\n\r\n");
    testInvalid("0\r\n\n");
    testInvalid("0\r\nNoColon\r\n\r\n");
    testInvalid("0\r\nBad Name: 1\r\n\r\n");
    testInvalid("0\r\nX-Bad: a\x01b\r\n\r\n");
    testInvalid("0\r\nX-Tail: ok\r\n");
    testInvalid("0\r\nX-Tail: ok\n\r\n");
    testInvalid("5\r\nabc\r\n0\r\n\r\n");
    testInvalid("0\r\nX-Tail: ok\r\n\r");

    // Line and trailer size limits.
    {
        std::string big_ext = "0;";
        big_ext.append(ChunkedDecoder::max_line_bytes + 1UZ, 'x');
        big_ext.append("\r\n\r\n");
        testInvalid(big_ext);

        std::string big_trailer = "0\r\nX-Big: ";
        big_trailer.append(ChunkedDecoder::max_trailer_bytes + 1UZ, 'v');
        big_trailer.append("\r\n\r\n");
        testInvalid(big_trailer);
    }

    std::cout << "PASS ChunkedDecoder tests\n";
    return 0;
}
