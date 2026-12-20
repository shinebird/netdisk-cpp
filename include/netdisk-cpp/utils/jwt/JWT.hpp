#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace netdisk::utils::jwt
{
    class Signer
    {
        public:
            Signer();
            [[nodiscard]] auto issue(std::string_view username) const -> std::string;
            [[nodiscard]] auto verify(const std::string& token) const -> std::optional<std::string>;

        private:
            std::string key_;
    };
} // namespace netdisk::utils::jwt
