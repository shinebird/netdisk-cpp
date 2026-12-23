#include "TransferConnection.hpp"
#include "netdisk-cpp/service/generic/network/tcp/OutboundConnection.hpp"
#include "netdisk-cpp/service/http/HttpProxy.hpp"

#include <chrono>

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    TransferConnection::TransferConnection(const cobalt::executor& executor, TLS& tls,
                                           boost::urls::authority_view authority,
                                           std::stop_token stop, std::size_t tls_output_size)
        : authority_(authority), resolver_(std::make_shared<tcp::resolver>(executor)),
          socket_(std::make_shared<TLS::Stream>(
              tls.makeStream(tcp::socket(executor), authority_.host_address(), tls_output_size))),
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
    auto TransferConnection::connect(bool tls, const TransferProxy& proxy) -> cobalt::task<void>
    {
        if (stop_.stop_requested())
            throw std::runtime_error("Stopped");
        // Only the dial, proxy negotiation and TLS handshake have a deadline.
        auto timer =
            std::make_shared<asio::steady_timer>(socket_->get_executor(), std::chrono::seconds(30));
        timer->async_wait(
            [guard = std::weak_ptr(timer), resolver = resolver_,
             socket = socket_](boost::system::error_code ec)
            {
                if (ec || guard.expired())
                    return;
                resolver->cancel();
                boost::system::error_code ignored;
                socket->next_layer().close(ignored);
            });
        const auto host = authority_.host_address();
        std::string port =
            authority_.has_port() ? std::string(authority_.port()) : (tls ? "443" : "80");
        co_await generic::network::tcp::connectOutbound(socket_->next_layer(), *resolver_, host,
                                                        port, proxy, stop_);
        if (tls && proxy.type_ == ProxyType::http)
        {
            const auto target = std::string(authority_.encoded_host()) + ":" + port;
            co_await connectTunnel(socket_->next_layer(), target);
        }
        if (tls)
        {
            socket_->next_layer().setHelloLimit(proxy.tls_hello_record_bytes_);
            co_await socket_->async_handshake(asio::ssl::stream_base::client, cobalt::use_op);
        }
    }
} // namespace netdisk::service::http
