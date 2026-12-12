#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <stdexcept>
#include <utility>

#include <boost/asio/ssl/host_name_verification.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

namespace netdisk::utils::ssl
{
    namespace asio = boost::asio;

    ClientTLS::ClientTLS(bool verify_peer) : verify_peer_(verify_peer)
    {
        context_.set_verify_mode(verify_peer ? asio::ssl::verify_peer : asio::ssl::verify_none);
        if (verify_peer)
        {
            context_.set_default_verify_paths();
        }
    }

    auto ClientTLS::makeStream(asio::ip::tcp::socket socket, const std::string& host,
                               std::size_t output_buffer_size) -> Stream
    {
        if (host.empty() || host.contains('\0'))
        {
            throw std::invalid_argument("Missing or invalid TLS peer name");
        }
        Stream stream(std::move(socket), context_, 0, output_buffer_size);
        boost::system::error_code address_error;
        static_cast<void>(asio::ip::make_address(host, address_error));
        if (address_error && SSL_set_tlsext_host_name(stream.native_handle(), host.c_str()) != 1)
        {
            throw boost::system::system_error(static_cast<int>(ERR_get_error()),
                                              asio::error::get_ssl_category(), "Set TLS SNI");
        }
        if (verify_peer_)
        {
            stream.set_verify_callback(asio::ssl::host_name_verification(host));
        }
        return stream;
    }
} // namespace netdisk::utils::ssl
