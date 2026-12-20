#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "probe.grpc.pb.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <agrpc/client_rpc.hpp>
#include <agrpc/register_coroutine_rpc_handler.hpp>
#include <agrpc/server_rpc.hpp>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt.hpp>

#include <grpc/impl/channel_arg_names.h>
#include <grpcpp/grpcpp.h>

#include <openssl/sha.h>

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace pb = netdisk::probe;
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Service = pb::Benchmark;
    using Tcp = asio::ip::tcp;
    using Stream = asio::ssl::stream<Tcp::socket>;
    using cobalt::use_op;
    using netdisk::core::http::detail::WriteRemaining;

    constexpr std::size_t mib = 1024UZ * 1024;

    void check(bool success)
    {
        if (!success)
        {
            throw std::runtime_error("Benchmark protocol or data length mismatch");
        }
    }

    auto readFile(const char* path) -> std::string
    {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        check(input.good() && input.tellg() > 0);
        std::string bytes(static_cast<std::size_t>(input.tellg()), '\0');
        input.seekg(0);
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        check(input.good());
        return bytes;
    }

    struct Trial
    {
            std::string direction_;
            std::size_t block_{};
            std::string mode_;

            auto next() -> bool
            {
                if (!(std::cin >> direction_) || direction_ == "stop")
                {
                    return false;
                }
                check(static_cast<bool>(std::cin >> block_ >> mode_) && block_ > 0 &&
                      block_ <= mib);
                return true;
            }
    };

    // Same pre-faulted buffers for both transports. Check the complete output after timing.
    struct Payload
    {
            std::string source_;
            std::string sink_;
            std::size_t received_{};
            std::size_t messages_{};

            explicit Payload(const char* path)
                : source_(readFile(path)), sink_(source_.size(), '\0')
            {
            }

            void append(const pb::Block& message)
            {
                const auto& data = message.data();
                check(!data.empty() && data.size() <= sink_.size() - received_);
                data.copy(std::span(sink_).subspan(received_).data(), data.size());
                received_ += data.size();
                ++messages_;
            }

            void verify()
            {
                check(received_ == sink_.size());
                std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
                check(SHA256(reinterpret_cast<const unsigned char*>(sink_.data()), sink_.size(),
                             digest.data()) != nullptr);
                constexpr std::string_view hex = "0123456789abcdef";
                std::string output;
                for (const auto value : digest)
                {
                    output += hex.at(value >> 4);
                    output += hex.at(value & 15);
                }
                std::ranges::fill(sink_, '\0');
                std::cout << output << ' ' << received_ << ' ' << messages_ << '\n' << std::flush;
                received_ = messages_ = 0;
            }
    };

    void completed(const std::exception_ptr& error)
    {
        if (error)
        {
            std::rethrow_exception(error);
        }
    }

    struct CobaltTraits
    {
            using ReturnType = cobalt::task<void>;
            static auto completion_token(auto&, auto&) { return use_op; }
            static void co_spawn(const auto& executor, auto&, auto&, auto&& make_task)
            {
                cobalt::spawn(executor, make_task(), completed);
            }
    };

    // 'copy' includes staging the input before set_data, 'direct' fills the protobuf field.
    // 'fresh' differs from 'copy' only in the lifetime of the protobuf object.
    struct Blocks
    {
            std::string_view source_;
            std::size_t block_;
            std::string mode_;
            std::string scratch_;
            pb::Block message_;
            std::size_t offset_{};

            Blocks(std::string_view source, std::size_t block, std::string mode)
                : source_(source), block_(block), mode_(std::move(mode))
            {
                check(block > 0 && block <= mib);
                check(mode_ == "fresh" || mode_ == "copy" || mode_ == "direct");
                if (mode_ != "direct")
                {
                    scratch_.resize(block_);
                }
            }

            auto next() -> bool
            {
                const auto size = std::min(block_, source_.size() - offset_);
                if (size == 0)
                {
                    return false;
                }
                if (mode_ == "direct")
                {
                    auto& data = *message_.mutable_data();
                    data.resize(size);
                    source_.copy(data.data(), size, offset_);
                }
                else
                {
                    source_.copy(scratch_.data(), size, offset_);
                    if (mode_ == "fresh")
                    {
                        pb::Block empty;
                        message_.Swap(&empty);
                    }
                    message_.set_data(scratch_.data(), size);
                }
                offset_ += size;
                return true;
            }
    };

    using Push = agrpc::ServerRPC<&Service::AsyncService::RequestPush>;
    using Pull = agrpc::ServerRPC<&Service::AsyncService::RequestPull>;
    using Duplex = agrpc::ServerRPC<&Service::AsyncService::RequestPushWithReceipts>;
    using Exchange = agrpc::ServerRPC<&pb::Probe::AsyncService::RequestExchange>;

    // Change one public channel argument at a time, on both endpoints.
    void configure(std::string_view profile, auto set)
    {
        if (profile == "read64")
        {
            set(GRPC_ARG_TCP_READ_CHUNK_SIZE, 65536);
        }
        else if (profile == "frame256")
        {
            set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 262144);
        }
        else if (profile == "no-bdp")
        {
            set(GRPC_ARG_HTTP2_BDP_PROBE, 0);
        }
        else
        {
            check(profile == "default");
        }
    }

    void grpcServer(Payload& data, const char* cert, const char* key, std::string_view profile)
    {
        grpc::SslServerCredentialsOptions tls;
        tls.pem_key_cert_pairs.push_back({readFile(key), readFile(cert)});
        Service::AsyncService service;
        pb::Probe::AsyncService echo;
        grpc::ServerBuilder builder;
        configure(profile,
                  [&](const char* name, int value) { builder.AddChannelArgument(name, value); });
        agrpc::GrpcContext context(builder.AddCompletionQueue());
        int port{};
        builder.AddListeningPort("127.0.0.1:0", grpc::SslServerCredentials(tls), &port);
        builder.RegisterService(&service);
        builder.RegisterService(&echo);
        auto server = builder.BuildAndStart();
        check(server && port != 0);
        std::thread worker(
            [&]
            {
                cobalt::this_thread::set_executor(context.get_executor());
                agrpc::register_coroutine_rpc_handler<Push, CobaltTraits>(
                    context, service,
                    [&](Push& rpc) -> cobalt::task<void>
                    {
                        pb::Block block;
                        while (co_await rpc.read(block, use_op))
                        {
                            data.append(block);
                        }
                        pb::TransferStats stats;
                        stats.set_received(data.received_);
                        stats.set_messages(data.messages_);
                        co_await rpc.finish(stats, grpc::Status::OK, use_op);
                    },
                    &completed);
                agrpc::register_coroutine_rpc_handler<Pull, CobaltTraits>(
                    context, service,
                    [&](Pull& rpc, pb::PullRequest& request) -> cobalt::task<void>
                    {
                        Blocks blocks(data.source_, request.block_bytes(), request.mode());
                        while (blocks.next())
                        {
                            if (!(co_await rpc.write(blocks.message_, use_op)))
                            {
                                break;
                            }
                        }
                        co_await rpc.finish(grpc::Status::OK, use_op);
                    },
                    &completed);
                agrpc::register_coroutine_rpc_handler<Duplex, CobaltTraits>(
                    context, service,
                    [&](Duplex& rpc) -> cobalt::task<void>
                    {
                        pb::Block block;
                        pb::Receipt receipt;
                        while (co_await rpc.read(block, use_op))
                        {
                            data.append(block);
                            if (data.received_ - receipt.received() >= 4 * mib ||
                                data.received_ == data.sink_.size())
                            {
                                receipt.set_received(data.received_);
                                if (!(co_await rpc.write(receipt, use_op)))
                                {
                                    break;
                                }
                            }
                        }
                        co_await rpc.finish(grpc::Status::OK, use_op);
                    },
                    &completed);
                agrpc::register_coroutine_rpc_handler<Exchange, CobaltTraits>(
                    context, echo,
                    [](Exchange& rpc) -> cobalt::task<void>
                    {
                        pb::Block block;
                        while (co_await rpc.read(block, use_op))
                        {
                            if (!(co_await rpc.write(block, use_op)))
                            {
                                break;
                            }
                        }
                        co_await rpc.finish(grpc::Status::OK, use_op);
                    },
                    &completed);
                context.run();
            });
        std::cout << port << '\n' << std::flush;
        std::string command;
        while (std::cin >> command && command == "verify")
        {
            asio::post(context.get_executor(), [&] { data.verify(); });
        }
        server->Shutdown(std::chrono::system_clock::now() + 1s);
        worker.join();
    }

    auto exchange(agrpc::GrpcContext& context, Service::Stub& stub, pb::Probe::Stub& echo,
                  const Trial& trial, Payload& data) -> cobalt::task<void>
    {
        const auto deadline = std::chrono::system_clock::now() + 60s;
        grpc::Status status;
        if (trial.direction_ == "pull")
        {
            agrpc::ClientRPC<&Service::Stub::PrepareAsyncPull> rpc(context);
            rpc.context().set_deadline(deadline);
            pb::PullRequest request;
            request.set_block_bytes(static_cast<unsigned>(trial.block_));
            request.set_mode(trial.mode_);
            check(co_await rpc.start(stub, request, use_op));
            pb::Block block;
            while (co_await rpc.read(block, use_op))
            {
                data.append(block);
            }
            status = co_await rpc.finish(use_op);
        }
        else
        {
            Blocks blocks(data.source_, trial.block_, trial.mode_);
            if (trial.direction_ == "push")
            {
                agrpc::ClientRPC<&Service::Stub::PrepareAsyncPush> rpc(context);
                rpc.context().set_deadline(deadline);
                pb::TransferStats stats;
                check(co_await rpc.start(stub, stats, use_op));
                while (blocks.next())
                {
                    check(co_await rpc.write(blocks.message_, use_op));
                }
                // Client-streaming finish also closes the request stream in asio-grpc.
                status = co_await rpc.finish(use_op);
                check(stats.received() == data.source_.size());
            }
            else if (trial.direction_ == "receipt")
            {
                agrpc::ClientRPC<&Service::Stub::PrepareAsyncPushWithReceipts> rpc(context);
                rpc.context().set_deadline(deadline);
                check(co_await rpc.start(stub, use_op));
                auto send = [&]() -> cobalt::task<void>
                {
                    while (blocks.next())
                    {
                        check(co_await rpc.write(blocks.message_, use_op));
                    }
                    check(co_await rpc.writes_done(use_op));
                };
                auto read = [&]() -> cobalt::task<void>
                {
                    pb::Receipt receipt;
                    std::size_t last{};
                    while (co_await rpc.read(receipt, use_op))
                    {
                        check(receipt.received() > last);
                        last = receipt.received();
                    }
                    check(last == data.source_.size());
                };
                co_await cobalt::join(send(), read());
                status = co_await rpc.finish(use_op);
            }
            else
            {
                check(trial.direction_ == "echo");
                agrpc::ClientRPC<&pb::Probe::Stub::PrepareAsyncExchange> rpc(context);
                rpc.context().set_deadline(deadline);
                check(co_await rpc.start(echo, use_op));
                pb::Block block;
                while (blocks.next())
                {
                    check(co_await rpc.write(blocks.message_, use_op));
                    check(co_await rpc.read(block, use_op));
                    data.append(block);
                }
                check(co_await rpc.writes_done(use_op));
                check(!(co_await rpc.read(block, use_op)));
                status = co_await rpc.finish(use_op);
            }
        }
        if (!status.ok())
        {
            throw std::runtime_error(status.error_message());
        }
    }

    void elapsed(Clock::time_point start)
    {
        const auto duration =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        std::cout << duration.count() << '\n' << std::flush;
    }

    void grpcClient(Payload& data, const char* cert, const std::string& port,
                    std::string_view profile)
    {
        grpc::ChannelArguments args;
        configure(profile, [&](const char* name, int value) { args.SetInt(name, value); });
        args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
        grpc::SslCredentialsOptions tls;
        tls.pem_root_certs = readFile(cert);
        auto channel =
            grpc::CreateCustomChannel("127.0.0.1:" + port, grpc::SslCredentials(tls), args);
        check(channel->WaitForConnected(std::chrono::system_clock::now() + 15s));
        auto stub = Service::NewStub(channel);
        auto echo = pb::Probe::NewStub(channel);
        agrpc::GrpcContext context;
        cobalt::this_thread::set_executor(context.get_executor());
        std::cout << "ready" << '\n' << std::flush;
        Trial trial;
        while (trial.next())
        {
            context.reset();
            std::exception_ptr failure;
            const auto start = Clock::now();
            cobalt::spawn(context.get_executor(), exchange(context, *stub, *echo, trial, data),
                          [&](std::exception_ptr error) { failure = std::move(error); });
            context.run();
            completed(failure);
            elapsed(start);
            if (trial.direction_ == "pull" || trial.direction_ == "echo")
            {
                std::string command;
                check(static_cast<bool>(std::cin >> command) && command == "verify");
                data.verify();
            }
        }
    }

    // Fixed HTTP/1.1 messages on a reused TLS connection. Compare the entire header and
    // read exactly its length so that no prefetched body bytes are lost between trials.
    auto httpTrial(Stream& stream, Payload& data, const Trial& trial, bool server)
        -> cobalt::task<void>
    {
        const bool push = trial.direction_ == "push";
        check(push || trial.direction_ == "pull");
        const auto length = std::to_string(data.source_.size());
        const std::string request =
            std::string(push ? "POST" : "GET") +
            " /bench HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " + (push ? length : "0") +
            "\r\n\r\n";
        const std::string response =
            "HTTP/1.1 200 OK\r\nContent-Length: " + (push ? std::string("0") : length) + "\r\n\r\n";
        auto header = [&](const std::string& expected, bool send) -> cobalt::task<void>
        {
            if (send)
            {
                co_await asio::async_write(stream, asio::buffer(expected), use_op);
            }
            else
            {
                std::string bytes(expected.size(), '\0');
                co_await asio::async_read(stream, asio::buffer(bytes), use_op);
                check(bytes == expected);
            }
        };
        co_await header(request, !server);
        if (!push)
        {
            co_await header(response, server);
        }
        std::vector<char> buffer(trial.block_);
        for (std::size_t pos = 0; pos < data.source_.size();)
        {
            const auto count = std::min(trial.block_, data.source_.size() - pos);
            if (push != server)
            {
                data.source_.copy(buffer.data(), count, pos);
                co_await asio::async_write(stream, asio::buffer(buffer.data(), count),
                                           WriteRemaining{count}, use_op);
            }
            else
            {
                co_await asio::async_read(stream, asio::buffer(buffer.data(), count),
                                          WriteRemaining{count}, use_op);
                std::memcpy(std::span(data.sink_).subspan(pos).data(), buffer.data(), count);
                data.received_ += count;
                ++data.messages_;
            }
            pos += count;
        }
        if (push)
        {
            co_await header(response, server);
        }
    }

    void https(Payload& data, const char* cert, const char* endpoint, bool server)
    {
        asio::io_context io(1);
        cobalt::this_thread::set_executor(io.get_executor());
        asio::ssl::context tls(asio::ssl::context::tlsv13);
        const auto address = asio::ip::address_v4::loopback();
        Tcp::socket socket(io);
        if (server)
        {
            tls.use_certificate_chain_file(cert);
            tls.use_private_key_file(endpoint, asio::ssl::context::pem);
            Tcp::acceptor acceptor(io, {address, 0});
            std::cout << acceptor.local_endpoint().port() << '\n' << std::flush;
            acceptor.accept(socket);
        }
        else
        {
            tls.load_verify_file(cert);
            tls.set_verify_mode(asio::ssl::verify_peer);
            tls.set_verify_callback(asio::ssl::host_name_verification("127.0.0.1"));
            socket.connect({address, static_cast<unsigned short>(std::stoul(endpoint))});
        }
        socket.set_option(Tcp::no_delay(true));
        // Same TLS output capacities as the HTTP tar sender and download server.
        Stream stream(std::move(socket), tls, 0, (server ? 260UZ : 1028UZ) * 1024);
        stream.handshake(server ? asio::ssl::stream_base::server : asio::ssl::stream_base::client);
        std::cout << "ready" << '\n' << std::flush;
        Trial trial;
        while (trial.next())
        {
            io.restart();
            std::exception_ptr failure;
            const auto start = Clock::now();
            cobalt::spawn(io.get_executor(), httpTrial(stream, data, trial, server),
                          [&](std::exception_ptr error) { failure = std::move(error); });
            io.run();
            completed(failure);
            elapsed(start);
            if ((trial.direction_ == "push") == server)
            {
                std::string command;
                check(static_cast<bool>(std::cin >> command) && command == "verify");
                data.verify();
            }
        }
    }
} // namespace

auto main(int argc, char** argv) -> int
try
{
    if (argc != 6 && argc != 7)
    {
        throw std::runtime_error(
            "Expected grpc|https server|client SAMPLE CERT KEY|PORT [PROFILE]");
    }
    const std::span args(argv, static_cast<std::size_t>(argc));
    Payload data(args[3]);
    const bool server = std::string_view(args[2]) == "server";
    const std::string_view profile = argc == 7 ? args[6] : "default";
    check(server || std::string_view(args[2]) == "client");
    if (std::string_view(args[1]) == "https")
    {
        https(data, args[4], args[5], server);
    }
    else if (server)
    {
        grpcServer(data, args[4], args[5], profile);
    }
    else
    {
        grpcClient(data, args[4], args[5], profile);
    }
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
