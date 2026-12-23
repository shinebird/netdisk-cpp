#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk-cpp/service/generic/network/tcp/OutboundConnection.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/HttpProxy.hpp"
#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"

#include <array>
#include <chrono>
#include <set>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

#include <openssl/evp.h>
#include <openssl/rand.h>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace wire = boost::beast::http;
        namespace network = generic::network::tcp;
        using Tcp = asio::ip::tcp;

        struct Tunnel
        {
                Tcp::socket local_, remote_;
                Tcp::resolver resolver_;
                asio::steady_timer timeout_;
                std::stop_source stop_;
                explicit Tunnel(Tcp::socket socket)
                    : local_(std::move(socket)), remote_(local_.get_executor()),
                      resolver_(local_.get_executor()), timeout_(local_.get_executor())
                {
                }
                void close()
                {
                    stop_.request_stop();
                    resolver_.cancel();
                    timeout_.cancel();
                    boost::system::error_code ec;
                    local_.close(ec);
                    remote_.close(ec);
                }
                auto forward(bool sending) -> cobalt::task<void>
                {
                    auto& input = sending ? local_ : remote_;
                    auto& output = sending ? remote_ : local_;
                    std::vector<unsigned char> data(64 * 1024);
                    while (!stop_.stop_requested())
                    {
                        auto n = co_await input.async_read_some(asio::buffer(data), cobalt::use_op);
                        co_await asio::async_write(output, asio::buffer(data.data(), n),
                                                   cobalt::use_op);
                    }
                }
                auto hello(std::size_t limit) -> cobalt::task<void>
                {
                    utils::ssl::HelloRecords hello(limit);
                    std::vector<std::uint8_t> packet(16389);
                    while (hello.active())
                    {
                        auto n =
                            co_await local_.async_read_some(asio::buffer(packet), cobalt::use_op);
                        auto records = hello.feed(std::span(packet).first(n));
                        if (!records.empty())
                            co_await asio::async_write(remote_, asio::buffer(records),
                                                       cobalt::use_op);
                    }
                }
        };

        struct Bridge : std::enable_shared_from_this<Bridge>
        {
                cobalt::executor ex_{asio::make_strand(cobalt::this_thread::get_executor())};
                Tcp::acceptor listener_{ex_, Tcp::endpoint(asio::ip::address_v4::loopback(), 0),
                                        false};
                std::set<std::shared_ptr<Tunnel>> active_;
                const network::OutboundOptions options_;
                const std::string host_, port_, authority_;
                std::string secret_, auth_;
                // The CONNECT name is a loopback placeholder. Even a proxy bypass cannot dial the
                // remote host.
                const std::string local_port_ = std::to_string(listener_.local_endpoint().port());
                const std::string local_target_ = "127.0.0.2:" + local_port_;
                Bridge(network::OutboundOptions options, std::string host, std::string port,
                       std::string authority)
                    : options_(std::move(options)), host_(std::move(host)), port_(std::move(port)),
                      authority_(std::move(authority))
                {
                    std::array<unsigned char, 24> nonce{};
                    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1)
                        throw std::runtime_error("Cannot initialize local connection");
                    secret_ = "netdisk:" +
                              transfer::hex(std::string_view(
                                  reinterpret_cast<const char*>(nonce.data()), nonce.size()));
                    std::array<unsigned char, 128> encoded{};
                    auto n = EVP_EncodeBlock(encoded.data(),
                                             reinterpret_cast<const unsigned char*>(secret_.data()),
                                             static_cast<int>(secret_.size()));
                    auth_ = "Basic " + std::string(reinterpret_cast<const char*>(encoded.data()),
                                                   static_cast<std::size_t>(n));
                }
                void close()
                {
                    boost::system::error_code ec;
                    listener_.close(ec);
                    for (auto& connection : active_)
                        connection->close();
                }
                auto serve(std::shared_ptr<Tunnel> t) -> cobalt::task<void>
                {
                    t->timeout_.expires_after(std::chrono::seconds(30));
                    t->timeout_.async_wait(
                        [t](boost::system::error_code ec)
                        {
                            if (!ec)
                                t->close();
                        });
                    boost::beast::flat_buffer buffer(4096);
                    wire::request_parser<wire::empty_body> req;
                    req.header_limit(4096);
                    co_await wire::async_read_header(t->local_, buffer, req, cobalt::use_op);
                    auto& h = req.get();
                    if (buffer.size() || h.method() != wire::verb::connect ||
                        h.target() != local_target_ ||
                        h.count(wire::field::proxy_authorization) != 1 ||
                        h[wire::field::proxy_authorization] != auth_)
                        co_return;
                    co_await network::connectOutbound(t->remote_, t->resolver_, host_, port_,
                                                      options_, t->stop_.get_token());
                    if (options_.type_ == network::ProxyType::http)
                        co_await http::connectTunnel(t->remote_, authority_);
                    static constexpr std::string_view ok =
                        "HTTP/1.1 200 Connection Established\r\n\r\n";
                    co_await asio::async_write(t->local_, asio::buffer(ok), cobalt::use_op);
                    if (options_.tls_hello_record_bytes_)
                        co_await t->hello(options_.tls_hello_record_bytes_);
                    t->timeout_.cancel();
                    cobalt::spawn(
                        ex_, t->forward(false),
                        asio::bind_executor(ex_, [t](std::exception_ptr) { t->close(); }));
                    co_await t->forward(true);
                }
                auto accept() -> cobalt::task<void>
                {
                    while (listener_.is_open())
                    {
                        auto conn = co_await listener_.async_accept(cobalt::use_op);
                        if (active_.size() >= 8)
                            continue;
                        auto t = std::make_shared<Tunnel>(std::move(conn));
                        active_.insert(t);
                        cobalt::spawn(
                            ex_, serve(t),
                            asio::bind_executor(ex_,
                                                [self = shared_from_this(), t](std::exception_ptr)
                                                {
                                                    t->close();
                                                    self->active_.erase(t);
                                                }));
                    }
                }
        };
        struct Handle
        {
                std::shared_ptr<Bridge> bridge_;
                std::shared_ptr<::grpc::Channel> channel_;
                void stop() const
                {
                    asio::post(bridge_->ex_, [b = bridge_] { b->close(); });
                }
                ~Handle() { stop(); }
        };
    } // namespace
    auto createChannel(const client::ClientOptions& options, bool direct)
        -> std::shared_ptr<::grpc::Channel>
    {
        const auto url = boost::urls::parse_uri(options.server_).value();
        const auto port = std::to_string(options.grpc_port_);
        const auto target = std::string(url.encoded_host()) + ":" + port;
        ::grpc::ChannelArguments args;
        auto tls = ::grpc::SslCredentials({options.trust_.pem(), {}, {}});
        if (options.outbound_.type_ == network::ProxyType::direct &&
            !options.outbound_.tls_hello_record_bytes_)
        {
            if (direct)
                args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
            return ::grpc::CreateCustomChannel(target, tls, args);
        }
        utils::ssl::validateHelloLimit(options.outbound_.tls_hello_record_bytes_);
        auto b = std::make_shared<Bridge>(options.outbound_, url.host_address(), port, target);
        auto handle = std::make_shared<Handle>();
        handle->bridge_ = b;
        args.SetString(GRPC_ARG_DEFAULT_AUTHORITY, target);
        args.SetString(GRPC_ARG_HTTP_PROXY,
                       "http://" + b->secret_ + "@127.0.0.1:" + b->local_port_);
        handle->channel_ = ::grpc::CreateCustomChannel(b->local_target_, tls, args);
        cobalt::spawn(b->ex_, b->accept(),
                      asio::bind_executor(b->ex_, [b](std::exception_ptr) { b->close(); }));
        return {handle, handle->channel_.get()};
    }
} // namespace netdisk::service::grpc
