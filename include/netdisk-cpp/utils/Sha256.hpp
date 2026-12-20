#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <openssl/evp.h>

namespace netdisk::utils
{
    class Sha256
    {
            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_{EVP_MD_CTX_new(),
                                                                         EVP_MD_CTX_free};
            static void verify(bool ok)
            {
                if (!ok)
                    throw std::runtime_error("SHA-256 failed");
            }

        public:
            Sha256() { verify(ctx_ && EVP_DigestInit_ex(ctx_.get(), EVP_sha256(), nullptr) == 1); }
            void add(std::string_view bytes)
            {
                verify(EVP_DigestUpdate(ctx_.get(), bytes.data(), bytes.size()) == 1);
            }
            auto clone() const -> Sha256
            {
                Sha256 copy;
                verify(EVP_MD_CTX_copy_ex(copy.ctx_.get(), ctx_.get()) == 1);
                return copy;
            }
            auto digest() const -> std::string
            {
                auto copy = clone();
                std::string result(32, '\0');
                verify(EVP_DigestFinal_ex(copy.ctx_.get(),
                                          reinterpret_cast<unsigned char*>(result.data()),
                                          nullptr) == 1);
                return result;
            }
    };

} // namespace netdisk::utils
