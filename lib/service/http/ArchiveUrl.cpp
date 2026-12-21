#include "ArchiveUrl.hpp"
#include "TransferConnection.hpp"

#include <optional>
#include <stdexcept>
#include <string>

#include <boost/beast/core/flat_buffer.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;

    namespace
    {
        template <class Stream>
        auto fetch(Stream& stream, const http::request<http::empty_body>& request,
                   const ArchiveConsumer& consume) -> cobalt::task<std::optional<std::string>>
        {
            co_await http::async_write(stream, request, cobalt::use_op);
            boost::beast::flat_buffer buffer;
            for (;;)
            {
                http::response_parser<http::buffer_body> parser;
                parser.body_limit(boost::none);
                co_await http::async_read_header(stream, buffer, parser, cobalt::use_op);
                const auto& response = parser.get();
                const auto code = response.result_int();
                if (code >= 100 && code < 200 && code != 101)
                    continue;
                if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                {
                    auto location = response[http::field::location];
                    if (response.count(http::field::location) != 1 || location.empty())
                        throw std::runtime_error("Invalid archive redirect");
                    co_return std::string(location);
                }
                if (code < 200 || code >= 300 || code == 206 ||
                    response.count(http::field::content_range))
                    throw std::runtime_error("Unexpected archive HTTP status " +
                                             std::to_string(code));
                buffer.reserve(64U * 1024U);
                co_await consume(core::http::fromHttpBody(stream, buffer, parser));
                if (!parser.is_done())
                    throw std::runtime_error("Incomplete archive response");
                co_return std::nullopt;
            }
        }
    } // namespace

    auto fetchArchive(std::string_view source, utils::ssl::ClientTLS& client,
                      const TransferProxy& proxy, std::stop_token stop, ArchiveConsumer consume)
        -> cobalt::task<void>
    {
        auto executor = co_await cobalt::this_coro::executor;
        const auto parsed = boost::urls::parse_uri(source);
        if (!parsed)
            throw std::invalid_argument("Invalid archive URL");
        boost::urls::url url(*parsed);
        for (int redirects = 0; redirects <= 10; ++redirects)
        {
            const bool tls = url.scheme_id() == boost::urls::scheme::https;
            if ((!tls && url.scheme_id() != boost::urls::scheme::http) || url.has_userinfo() ||
                url.host().empty() || (url.has_port() && !url.port_number()))
                throw std::invalid_argument("Invalid URL");
            url.remove_fragment();
            TransferConnection peer(executor, client,
                                    boost::urls::parse_authority(url.encoded_authority()).value(),
                                    stop);
            if (stop.stop_requested())
                throw std::runtime_error("Stopped");
            co_await peer.connect(tls, proxy);
            std::string target = url.encoded_path().empty() ? "/" : std::string(url.encoded_path());
            if (url.has_query())
                target += "?" + std::string(url.encoded_query());
            if (!tls && proxy.type_ == ProxyType::http)
                target = url.buffer();
            http::request<http::empty_body> request(http::verb::get, target, 11);
            request.set(http::field::host, url.encoded_authority());
            request.set(http::field::accept_encoding, "identity");
            request.keep_alive(false);
            std::optional<std::string> location;
            if (tls)
            {
                location = co_await fetch(peer.stream(), request, consume);
            }
            else
                location = co_await fetch(peer.stream().next_layer(), request, consume);
            if (!location)
                co_return;
            const auto next = boost::urls::parse_uri_reference(*location);
            if (!next || !url.resolve(*next))
                throw std::runtime_error("Invalid archive redirect");
        }
        throw std::runtime_error("Too many redirects");
    }
} // namespace netdisk::service::http
