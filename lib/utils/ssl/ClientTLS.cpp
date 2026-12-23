#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <boost/asio/ssl/host_name_verification.hpp>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

namespace netdisk::utils::ssl
{
    namespace asio = boost::asio;

    TrustStore::TrustStore(const std::string& file)
    {
        if (file.empty() || file.contains('\0'))
            throw std::invalid_argument("Specify a PEM file for --tls-ca-file");
        const std::filesystem::path path(std::u8string(file.begin(), file.end()));
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        const std::streamoff size = stream.tellg();
        if (size <= 0 || size > 16 * 1024 * 1024)
            throw std::invalid_argument("Cannot read --tls-ca-file (expected 1 byte to 16 MiB)");
        std::string text(static_cast<std::size_t>(size), '\0');
        if (!stream.seekg(0).read(text.data(), size))
            throw std::invalid_argument("Cannot read --tls-ca-file");

        // A PEM reader can silently skip unrelated objects, including private keys.
        // Consume every block explicitly and provide the same certificates to both transports.
        constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----";
        constexpr std::string_view end = "-----END CERTIFICATE-----";
        std::string_view input(text);
        if (input.starts_with("\xef\xbb\xbf"))
            input.remove_prefix(3);
        std::string roots;
        while (true)
        {
            const auto offset = input.find_first_not_of(" \r\n\t");
            if (offset == input.npos)
                break;
            input.remove_prefix(offset);
            auto finish = input.find(end);
            if (!input.starts_with(begin) || finish == input.npos ||
                input.find("-----", begin.size()) != finish ||
                input.substr(0, finish).contains('\0'))
                throw std::invalid_argument("Expected only PEM certificates in --tls-ca-file");
            finish += end.size();
            std::unique_ptr<BIO, decltype(&BIO_free)> bio(
                BIO_new_mem_buf(input.data(), static_cast<int>(finish)), BIO_free);
            std::unique_ptr<X509, decltype(&X509_free)> cert(
                bio ? PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr) : nullptr, X509_free);
            if (!cert)
            {
                ERR_clear_error();
                throw std::invalid_argument("Invalid certificate in --tls-ca-file");
            }
            roots.append(input.substr(0, finish));
            roots.push_back('\n');
            input.remove_prefix(finish);
        }
        if (roots.empty())
            throw std::invalid_argument("No certificates in --tls-ca-file");
        pem_ = std::make_shared<const std::string>(std::move(roots));
    }

    auto TrustStore::pem() const -> const std::string&
    {
        static const std::string empty;
        return pem_ ? *pem_ : empty;
    }

    ClientTLS::ClientTLS(bool verify_peer, const TrustStore& trust) : verify_peer_(verify_peer)
    {
        context_.set_verify_mode(verify_peer ? asio::ssl::verify_peer : asio::ssl::verify_none);
        if (!trust.pem().empty())
        {
            if (!verify_peer)
                throw std::invalid_argument("--tls-ca-file requires TLS peer verification");
            context_.add_certificate_authority(asio::buffer(trust.pem()));
        }
        else if (verify_peer)
            context_.set_default_verify_paths();
    }

    auto ClientTLS::makeStream(asio::ip::tcp::socket socket, const std::string& host,
                               std::size_t output_buffer_size) -> Stream
    {
        if (host.empty() || host.contains('\0'))
        {
            throw std::invalid_argument("Missing or invalid TLS peer name");
        }
        Stream stream(ClientSocket(std::move(socket)), context_, 0, output_buffer_size);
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
