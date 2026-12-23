#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>

namespace netdisk::service::generic::network::tcp
{
    enum class ProxyType
    {
        direct,
        http,
        socks5
    };

    struct OutboundOptions
    {
            ProxyType type_{ProxyType::direct};
            std::string host_;
            std::string port_;
            std::string username_;
            std::string password_;
            std::size_t tls_hello_record_bytes_{};
    };

    class ProxyError : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };
} // namespace netdisk::service::generic::network::tcp
