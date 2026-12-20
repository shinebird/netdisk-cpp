#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

namespace netdisk::service::transfer
{
    auto hex(std::string_view raw) -> std::string
    {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string text;
        text.reserve(2 * raw.size());
        for (unsigned char b : raw)
        {
            text += digits[b >> 4];
            text += digits[b & 15];
        }
        return text;
    }
    auto binary(std::string_view text, std::size_t bytes) -> std::string
    {
        if (text.size() != 2 * bytes)
            throw UploadError(Issue::invalid, "Invalid hex length");
        auto value = [](char c) -> int
        {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            throw UploadError(Issue::invalid, "Invalid hex");
        };
        std::string result;
        for (std::size_t i = 0; i < text.size(); i += 2)
            result += static_cast<char>((value(text[i]) << 4) | value(text[i + 1]));
        return result;
    }

} // namespace netdisk::service::transfer
