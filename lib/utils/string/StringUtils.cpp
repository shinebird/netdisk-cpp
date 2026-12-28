#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ostream>

#include <eve/eve.hpp>
#include <eve/module/algo.hpp>
#include <eve/module/core.hpp>

namespace netdisk::utils::string
{
    namespace
    {
        constexpr std::size_t iequals_eve_threshold = 8UZ;
        constexpr std::size_t trim_eve_threshold = 16UZ;

        constexpr auto isOwsChar(char ch) noexcept -> bool { return ch == ' ' || ch == '\t'; }
    } // namespace

    auto joinWithNewline(const std::vector<std::string>& lines) -> std::string
    {
        if (lines.empty())
        {
            return {};
        }

        // 1. 预计算总长度（与之前相同，这一步无法省略）
        size_t total = lines.size(); // N 个 '\n'
        for (const auto& line : lines)
        {
            total += line.size();
        }

        // 2. 一次性分配 + 直接填充，零额外检查
        std::string result;
        result.resize_and_overwrite(total,
                                    [&lines](char* buf, size_t n) -> size_t
                                    {
                                        char* p = buf;
                                        for (const auto& str : lines)
                                        {
                                            std::memcpy(p, str.data(), str.size());
                                            p += str.size();
                                            *(p++) = '\n';
                                        }
                                        return n; // 返回实际写入长度（此处 == n）
                                    });

        return result;
    }

    auto isAscii(std::string_view str) -> bool
    {
        auto first_non_ascii = eve::algo::find_if(str,
                                                  [](auto c) -> auto
                                                  {
                                                      auto uc =
                                                          eve::convert(c, eve::as<std::uint8_t>{});
                                                      return uc > 0x7F;
                                                  });

        return first_non_ascii == str.end();
    }

    // Scalar loops are kept for ASCII case conversion because Zen5 clang-cl auto-vectorization
    // matches or beats manual eve::wide<uint8_t>, and avoids dirtying unchanged cache lines.
    auto toLowerAscii(std::string_view str) -> std::string
    {
        std::string out;
        out.resize_and_overwrite(str.size(),
                                 [str](char* buf, std::size_t n) noexcept -> std::size_t
                                 {
                                     for (std::size_t i = 0UZ; i < n; ++i)
                                         buf[i] = toLowerAsciiChar(str[i]);
                                     return n;
                                 });
        return out;
    }

    auto toLowerAsciiInPlace(std::string& str) noexcept -> void
    {
        for (char& ch : str)
        {
            const auto uc = static_cast<unsigned char>(ch);
            if (uc >= 'A' && uc <= 'Z')
                ch = static_cast<char>(uc + 0x20U);
        }
    }

    auto toUpperAscii(std::string_view str) -> std::string
    {
        std::string out;
        out.resize_and_overwrite(str.size(),
                                 [str](char* buf, std::size_t n) noexcept -> std::size_t
                                 {
                                     for (std::size_t i = 0UZ; i < n; ++i)
                                         buf[i] = toUpperAsciiChar(str[i]);
                                     return n;
                                 });
        return out;
    }

    auto trimAsciiOws(std::string_view str) noexcept -> std::string_view
    {
        if (str.empty())
            return {};
        const auto is_ows = [](auto c)
        {
            const auto uc = eve::convert(c, eve::as<std::uint8_t>{});
            return (uc == std::uint8_t{' '}) || (uc == std::uint8_t{'\t'});
        };
        if (isOwsChar(str.front()))
        {
            if (str.size() >= trim_eve_threshold)
            {
                const auto first = eve::algo::find_if_not(str, is_ows);
                if (first == str.end())
                    return {};
                str.remove_prefix(static_cast<std::size_t>(first - str.begin()));
            }
            else
            {
                while (!str.empty() && isOwsChar(str.front()))
                    str.remove_prefix(1);
                if (str.empty())
                    return {};
            }
        }
        if (isOwsChar(str.back()))
        {
            if (str.size() >= trim_eve_threshold)
            {
                const auto last = eve::algo::find_last_if_not(str, is_ows);
                str = str.substr(0UZ, static_cast<std::size_t>(last - str.begin()) + 1UZ);
            }
            else
            {
                while (!str.empty() && isOwsChar(str.back()))
                    str.remove_suffix(1);
            }
        }
        return str;
    }

    auto iequalsAscii(std::string_view lhs, std::string_view rhs) noexcept -> bool
    {
        if (lhs.size() != rhs.size())
            return false;
        if (lhs.size() < iequals_eve_threshold)
        {
            for (std::size_t i = 0UZ; i < lhs.size(); ++i)
            {
                if (toLowerAsciiChar(lhs[i]) != toLowerAsciiChar(rhs[i]))
                    return false;
            }
            return true;
        }
        return eve::algo::equal(
            lhs, rhs,
            [](auto ca, auto cb)
            {
                const auto ua = eve::convert(ca, eve::as<std::uint8_t>{});
                const auto ub = eve::convert(cb, eve::as<std::uint8_t>{});
                const auto la = eve::if_else((ua >= std::uint8_t{'A'}) && (ua <= std::uint8_t{'Z'}),
                                             ua + std::uint8_t{0x20U}, ua);
                const auto lb = eve::if_else((ub >= std::uint8_t{'A'}) && (ub <= std::uint8_t{'Z'}),
                                             ub + std::uint8_t{0x20U}, ub);
                return la == lb;
            });
    }

    auto parseUint64(std::string_view str) noexcept -> std::optional<std::uint64_t>
    {
        if (str.empty())
            return std::nullopt;
        std::uint64_t value = 0;
        const auto [end, ec] = std::from_chars(str.data(), str.data() + str.size(), value);
        if (ec != std::errc{} || end != str.data() + str.size())
            return std::nullopt;
        return value;
    }
} // namespace netdisk::utils::string
