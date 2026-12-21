#pragma once

#include <array>
#include <stdexcept>
#include <string>
#include <string_view>

#include <openssl/evp.h>

namespace netdisk::service::http
{
    inline auto contentDigest(std::string_view digest) -> std::string
    {
        if (digest.size() != 32)
            throw std::invalid_argument("Invalid SHA-256");
        std::array<unsigned char, 45> data{};
        EVP_EncodeBlock(data.data(), reinterpret_cast<const unsigned char*>(digest.data()), 32);
        return "sha-256=:" + std::string(data.begin(), data.begin() + 44) + ":";
    }

    inline auto parseDigest(std::string_view field) -> std::string
    {
        std::array<unsigned char, 33> decoded{};
        if (field.size() != 54 ||
            EVP_DecodeBlock(decoded.data(),
                            reinterpret_cast<const unsigned char*>(field.data() + 9), 44) != 33)
            throw std::invalid_argument("Invalid Content-Digest");
        std::string digest(decoded.begin(), decoded.begin() + 32);
        if (contentDigest(digest) != field)
            throw std::invalid_argument("Invalid Content-Digest");
        return digest;
    }
} // namespace netdisk::service::http
