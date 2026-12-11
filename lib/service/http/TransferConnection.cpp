#include "TransferConnection.hpp"
#include <boost/asio/connect.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace cobalt = boost::cobalt;
    TransferConnection::TransferConnection(const cobalt::executor& executor, TLS& tls,
                                           boost::urls::authority_view authority,
                                           std::stop_token stop)
        : authority_(authority), resolver_(std::make_shared<tcp::resolver>(executor)),
          socket_(std::make_shared<TLS::Stream>(
              tls.makeStream(tcp::socket(executor), authority_.host_address()))),
          stop_(stop), cancel_(stop,
                               [executor, resolver = resolver_, socket = socket_]
                               {
                                   asio::post(executor,
                                              [resolver, socket]
                                              {
                                                  resolver->cancel();
                                                  boost::system::error_code ignored;
                                                  socket->next_layer().cancel(ignored);
                                                  socket->next_layer().shutdown(
                                                      tcp::socket::shutdown_both, ignored);
                                              });
                               })
    {
    }
    auto TransferConnection::connect(bool tls, const std::string& proxy,
                                     const std::string& proxy_port) -> cobalt::task<void>
    {
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        auto host = authority_.host_address();
        std::string port =
            authority_.has_port() ? std::string(authority_.port()) : (tls ? "443" : "80");
        tcp::resolver::results_type endpoints;
        auto resolve =
            asio::async_initiate<decltype(cobalt::use_op), void(boost::system::error_code)>(
                [&](auto complete)
                {
                    resolver_->async_resolve(proxy.empty() ? host : proxy,
                                             proxy.empty() ? port : proxy_port,
                                             [&, complete = std::move(complete)](
                                                 boost::system::error_code ec,
                                                 tcp::resolver::results_type result) mutable
                                             {
                                                 endpoints = std::move(result);
                                                 std::move(complete)(ec);
                                             });
                },
                cobalt::use_op);
        co_await resolve;
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        co_await asio::async_connect(socket_->next_layer(), endpoints, cobalt::use_op);
        if (tls && !proxy.empty())
        {
            auto target = std::string(authority_.encoded_host()) + ":" + port;
            http::request<http::empty_body> request(http::verb::connect, target, 11);
            request.set(http::field::host, target);
            co_await http::async_write(socket_->next_layer(), request, cobalt::use_op);
            beast::flat_buffer buffer;
            http::response_parser<http::empty_body> response;
            response.skip(true);
            co_await http::async_read_header(socket_->next_layer(), buffer, response,
                                             cobalt::use_op);
            if (response.get().result_int() / 100 != 2)
                throw std::runtime_error("Proxy rejected CONNECT");
        }
        if (tls)
            co_await socket_->async_handshake(asio::ssl::stream_base::client, cobalt::use_op);
    }
} // namespace netdisk::service::http
