#pragma once

#include <stdexcept>
#include <string>

namespace netdisk::service::http
{
    enum class ProxyType
    {
        direct,
        http,
        socks5
    };

    struct TransferProxy
    {
            ProxyType type_{ProxyType::direct};
            std::string host_;
            std::string port_;
            std::string username_;
            std::string password_;
    };

    class ProxyError : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };
} // namespace netdisk::service::http
