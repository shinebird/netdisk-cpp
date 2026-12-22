#pragma once

#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <cstddef>
#include <string>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>

namespace netdisk::utils::ssl
{
    class ClientTLS
    {
        public:
            explicit ClientTLS(bool verify_peer, const TrustStore& trust = {});
            using Stream = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;
            // Supply the destination's DNS name or IP literal, independently of its resolved
            // address.
            auto makeStream(boost::asio::ip::tcp::socket socket, const std::string& host,
                            std::size_t output_buffer_size = 0) -> Stream;

        private:
            bool verify_peer_;
            boost::asio::ssl::context context_{boost::asio::ssl::context::tls_client};
    };
} // namespace netdisk::utils::ssl
