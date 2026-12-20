#include "netdisk-cpp/utils/jwt/JWT.hpp"

#include <chrono>
#include <stdexcept>

#include <jwt-cpp/traits/boost-json/defaults.h>

#include <openssl/rand.h>

namespace netdisk::utils::jwt
{
    namespace
    {
        auto randomBytes(int size) -> std::string
        {
            std::string bytes(static_cast<std::size_t>(size), '\0');
            if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), size) != 1)
            {
                throw std::runtime_error("Unable to generate login key material");
            }
            return bytes;
        }

        auto tokenId() -> std::string
        {
            constexpr std::string_view digits = "0123456789abcdef";
            std::string identifier;
            for (const char raw : randomBytes(16))
            {
                const auto byte = static_cast<unsigned char>(raw);
                identifier += digits.at(byte >> 4);
                identifier += digits.at(byte & 15);
            }
            return identifier;
        }
    } // namespace

    Signer::Signer() : key_(randomBytes(64)) {}

    auto Signer::issue(std::string_view username) const -> std::string
    {
        return ::jwt::create()
            .set_subject(std::string(username))
            .set_id(tokenId())
            .set_issued_now()
            .set_expires_in(std::chrono::hours(2))
            .sign(::jwt::algorithm::hs512{key_});
    }

    auto Signer::verify(const std::string& token) const -> std::optional<std::string>
    {
        try
        {
            const auto decoded = ::jwt::decode(token);
            std::error_code error;
            ::jwt::verify().allow_algorithm(::jwt::algorithm::hs512{key_}).verify(decoded, error);
            if (!error && decoded.has_expires_at() && decoded.has_subject() &&
                decoded.get_expires_at() > std::chrono::system_clock::now())
            {
                return decoded.get_subject();
            }
        }
        catch (const std::exception&)
        {
            // Never log credentials or decoder diagnostics containing input.
            return {};
        }
        return {};
    }
} // namespace netdisk::utils::jwt
