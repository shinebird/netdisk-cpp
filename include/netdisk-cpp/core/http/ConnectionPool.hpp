#pragma once

#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include <boost/cobalt/op.hpp>

namespace netdisk::core::http
{
    struct PoolKey
    {
            std::string authority_;
            std::string outbound_;
            std::string trust_pem_;
            std::size_t tls_input_bytes_{};
            std::size_t tls_output_bytes_{};

            auto operator==(const PoolKey&) const -> bool = default;
    };

    struct PoolKeyHash
    {
            auto operator()(const PoolKey& key) const noexcept -> std::size_t;
    };

    class ConnectionPool
    {
        public:
            static auto take(const boost::cobalt::executor& executor, const PoolKey& key)
                -> std::shared_ptr<utils::ssl::ClientTLS::Stream>;
            static void put(const boost::cobalt::executor& executor, PoolKey key,
                            std::shared_ptr<utils::ssl::ClientTLS::Stream> stream);
    };
} // namespace netdisk::core::http
