#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"
#include "netdisk-cpp/core/http/Config.hpp"

#include <array>
#include <charconv>
#include <iostream>
#include <span>
#include <string_view>

#include <boost/asio/read.hpp>

#include <openssl/err.h>
#include <openssl/sslerr.h>

namespace asio = boost::asio;

auto main(int argc, char** argv) -> int
{
    if (argc != 4)
    {
        return 1;
    }
    const std::span arguments(argv, static_cast<std::size_t>(argc));
    const std::string_view port_text(arguments[1]);
    std::uint16_t port{};
    const auto* end = std::to_address(port_text.end());
    const auto result = std::from_chars(std::to_address(port_text.begin()), end, port);
    const std::string_view mode(arguments[3]);
    if (result.ec != std::errc{} || result.ptr != end || (mode != "true" && mode != "false"))
    {
        return 1;
    }
    try
    {
        asio::io_context context;
        netdisk::core::work::WorkManager workers(context.get_executor());
        netdisk::core::http::Config config(0, 1, nullptr, nullptr, nullptr, workers,
                                           mode == "true");
        asio::ip::tcp::socket socket(context);
        socket.connect({asio::ip::address_v6::loopback(), port});
        auto stream = config.getClientTLS().makeStream(std::move(socket), arguments[2]);
        boost::system::error_code error;
        static_cast<void>(stream.handshake(asio::ssl::stream_base::client, error));
        if (error)
        {
            std::cerr << error.message() << '\n';
            return error.category() == asio::error::get_ssl_category() &&
                           ERR_GET_REASON(static_cast<unsigned long>(error.value())) ==
                               SSL_R_CERTIFICATE_VERIFY_FAILED
                       ? 2
                       : 1;
        }
        std::array<char, 1> marker{};
        asio::read(stream, asio::buffer(marker));
        return marker.front() == 'Y' ? 0 : 1;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
