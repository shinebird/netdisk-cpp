#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include <boost/beast/http/error.hpp>
#include <boost/system/error_code.hpp>

namespace netdisk::core::http::detail
{
    // Streaming RFC 9112 section 7.1 chunked transfer-coding decoder.
    // Performs no allocations or I/O and returns zero-copy payload slices into caller storage.
    class ChunkedDecoder
    {
        public:
            struct Result
            {
                    std::size_t consumed_{};
                    std::string_view payload_;
                    std::string_view trailer_;
                    boost::system::error_code error_;
            };

            static constexpr std::size_t max_line_bytes = 8UZ * 1024;
            static constexpr std::size_t max_trailer_bytes = 16UZ * 1024;

            auto consume(std::string_view input) noexcept -> Result
            {
                namespace wire = boost::beast::http;

                if (input.empty() || state_ == State::done)
                    return {};

                if (state_ == State::data)
                {
                    const auto take =
                        static_cast<std::size_t>(std::min<std::uint64_t>(input.size(), remaining_));
                    remaining_ -= take;
                    if (remaining_ == 0U)
                        state_ = State::data_cr;
                    return {.consumed_ = take, .payload_ = input.substr(0U, take), .error_ = {}};
                }

                std::size_t index = 0;
                std::size_t trailer_begin = inTrailer() ? 0UZ : input.size();
                while (index < input.size() && state_ != State::data && state_ != State::done)
                {
                    const char ch = input[index];
                    ++index;

                    switch (state_)
                    {
                    case State::size_digits:
                        if (!consumeLineByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (const auto digit = hexValue(ch); digit >= 0)
                        {
                            const auto val = static_cast<std::uint64_t>(digit);
                            if (pending_size_ >
                                (std::numeric_limits<std::uint64_t>::max() - val) / 16UZ)
                                return {.consumed_ = index,
                                        .payload_ = {},
                                        .error_ =
                                            boost::system::error_code(wire::error::bad_chunk)};
                            pending_size_ = pending_size_ * 16UZ + val;
                            has_digit_ = true;
                        }
                        else if (has_digit_ && ch == '\r')
                        {
                            state_ = State::size_lf;
                        }
                        else if (has_digit_ && (ch == ' ' || ch == '\t'))
                        {
                            state_ = State::size_bws;
                        }
                        else if (has_digit_ && ch == ';')
                        {
                            state_ = State::size_ext;
                        }
                        else
                        {
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_chunk)};
                        }
                        break;

                    case State::size_bws:
                        if (!consumeLineByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch == ' ' || ch == '\t')
                            break;
                        if (ch == ';')
                        {
                            state_ = State::size_ext;
                            break;
                        }
                        if (ch == '\r')
                        {
                            state_ = State::size_lf;
                            break;
                        }
                        return {.consumed_ = index,
                                .payload_ = {},
                                .error_ = boost::system::error_code(wire::error::bad_chunk)};

                    case State::size_ext:
                        if (!consumeLineByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch == '\r')
                        {
                            state_ = State::size_lf;
                            break;
                        }
                        if (!isValidFieldValueChar(ch))
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(
                                        wire::error::bad_chunk_extension)};
                        break;

                    case State::size_lf:
                        if (!consumeLineByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch != '\n')
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_chunk)};
                        line_bytes_ = 0;
                        has_digit_ = false;
                        if (pending_size_ == 0U)
                        {
                            state_ = State::trailer_start;
                            trailer_begin = index;
                        }
                        else
                        {
                            remaining_ = pending_size_;
                            pending_size_ = 0;
                            state_ = State::data;
                        }
                        break;

                    case State::data_cr:
                        if (ch != '\r')
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_chunk)};
                        state_ = State::data_lf;
                        break;

                    case State::data_lf:
                        if (ch != '\n')
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_chunk)};
                        state_ = State::size_digits;
                        pending_size_ = 0;
                        line_bytes_ = 0;
                        has_digit_ = false;
                        break;

                    case State::trailer_start:
                        if (!consumeTrailerByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch == '\r')
                            state_ = State::trailer_end_lf;
                        else if (isTchar(ch))
                            state_ = State::trailer_name;
                        else
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_field)};
                        break;

                    case State::trailer_name:
                        if (!consumeTrailerByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch == ':')
                            state_ = State::trailer_value;
                        else if (!isTchar(ch))
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_field)};
                        break;

                    case State::trailer_value:
                        if (!consumeTrailerByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch == '\r')
                            state_ = State::trailer_line_lf;
                        else if (!isValidFieldValueChar(ch))
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::bad_value)};
                        break;

                    case State::trailer_line_lf:
                        if (!consumeTrailerByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch != '\n')
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ =
                                        boost::system::error_code(wire::error::bad_line_ending)};
                        state_ = State::trailer_start;
                        break;

                    case State::trailer_end_lf:
                        if (!consumeTrailerByte())
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ = boost::system::error_code(wire::error::header_limit)};
                        if (ch != '\n')
                            return {.consumed_ = index,
                                    .payload_ = {},
                                    .error_ =
                                        boost::system::error_code(wire::error::bad_line_ending)};
                        state_ = State::done;
                        break;

                    case State::data:
                    case State::done:
                        break;
                    }
                }
                const auto trailer = trailer_begin < index
                                         ? input.substr(trailer_begin, index - trailer_begin)
                                         : std::string_view{};
                return {.consumed_ = index, .payload_ = {}, .trailer_ = trailer, .error_ = {}};
            }

            auto isDone() const noexcept -> bool { return state_ == State::done; }
            auto inBody() const noexcept -> bool { return state_ == State::data; }
            auto inTrailer() const noexcept -> bool
            {
                return state_ == State::trailer_start || state_ == State::trailer_name ||
                       state_ == State::trailer_value || state_ == State::trailer_line_lf ||
                       state_ == State::trailer_end_lf;
            }
            auto remaining() const noexcept -> std::uint64_t { return remaining_; }

        private:
            enum class State : std::uint8_t
            {
                size_digits,
                size_bws,
                size_ext,
                size_lf,
                data,
                data_cr,
                data_lf,
                trailer_start,
                trailer_name,
                trailer_value,
                trailer_line_lf,
                trailer_end_lf,
                done,
            };

            static constexpr auto hexValue(char ch) noexcept -> int
            {
                if (ch >= '0' && ch <= '9')
                    return ch - '0';
                if (ch >= 'a' && ch <= 'f')
                    return 10 + (ch - 'a');
                if (ch >= 'A' && ch <= 'F')
                    return 10 + (ch - 'A');
                return -1;
            }

            static constexpr auto isValidFieldValueChar(char ch) noexcept -> bool
            {
                const auto uc = static_cast<unsigned char>(ch);
                return uc == '\t' || (uc >= 0x20U && uc != 0x7FU);
            }

            static constexpr auto isTchar(char ch) noexcept -> bool
            {
                const auto uc = static_cast<unsigned char>(ch);
                if ((uc >= '0' && uc <= '9') || (uc >= 'A' && uc <= 'Z') ||
                    (uc >= 'a' && uc <= 'z'))
                    return true;
                switch (ch)
                {
                case '!':
                case '#':
                case '$':
                case '%':
                case '&':
                case '\'':
                case '*':
                case '+':
                case '-':
                case '.':
                case '^':
                case '_':
                case '`':
                case '|':
                case '~':
                    return true;
                default:
                    return false;
                }
            }

            auto consumeLineByte() noexcept -> bool
            {
                if (line_bytes_ >= max_line_bytes)
                    return false;
                ++line_bytes_;
                return true;
            }

            auto consumeTrailerByte() noexcept -> bool
            {
                if (trailer_bytes_ >= max_trailer_bytes)
                    return false;
                ++trailer_bytes_;
                return true;
            }

            State state_{State::size_digits};
            bool has_digit_{false};
            std::uint64_t pending_size_{};
            std::uint64_t remaining_{};
            std::size_t line_bytes_{};
            std::size_t trailer_bytes_{};
    };
} // namespace netdisk::core::http::detail
