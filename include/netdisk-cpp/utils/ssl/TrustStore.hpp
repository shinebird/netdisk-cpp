#pragma once

#include <memory>
#include <string>

namespace netdisk::utils::ssl
{
    // Only a default-constructed store selects the transport's default trust roots.
    class TrustStore
    {
        public:
            TrustStore() = default;
            explicit TrustStore(const std::string& file);
            auto pem() const -> const std::string&;

        private:
            std::shared_ptr<const std::string> pem_;
    };
} // namespace netdisk::utils::ssl
