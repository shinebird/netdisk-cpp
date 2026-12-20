#include "probe.grpc.pb.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <agrpc/client_rpc.hpp>
#include <agrpc/register_coroutine_rpc_handler.hpp>
#include <agrpc/server_rpc.hpp>

#include <boost/cobalt.hpp>

#include <grpc/impl/channel_arg_names.h>
#include <grpcpp/grpcpp.h>

namespace
{
    namespace cobalt = boost::cobalt;
    using netdisk::probe::Block;
    using netdisk::probe::Probe;
    using namespace std::chrono_literals;

    void require(bool ok, const std::string& message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }

    std::string pem(const char* path)
    {
        std::ifstream input(path, std::ios::binary);
        require(input.good(), "Cannot open PEM file");
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    void completed(std::exception_ptr error)
    {
        if (error)
            std::rethrow_exception(error);
    }

    struct CobaltTraits
    {
            using ReturnType = cobalt::task<void>;
            static auto completion_token(auto&, auto&) { return cobalt::use_op; }
            static void co_spawn(const auto& executor, auto&, auto&, auto&& make_task)
            {
                cobalt::spawn(executor, make_task(), completed);
            }
    };

    void server(const char* cert, const char* key)
    {
        grpc::SslServerCredentialsOptions tls;
        tls.pem_key_cert_pairs.push_back({pem(key), pem(cert)});
        Probe::AsyncService service;
        grpc::ServerBuilder builder;
        agrpc::GrpcContext context(builder.AddCompletionQueue());
        int port{};
        builder.AddListeningPort("127.0.0.1:0", grpc::SslServerCredentials(tls), &port);
        builder.RegisterService(&service);
        auto instance = builder.BuildAndStart();
        require(instance && port, "Failed to bind gRPC listener");
        using Echo = agrpc::ServerRPC<&Probe::AsyncService::RequestEcho>;
        using Exchange = agrpc::ServerRPC<&Probe::AsyncService::RequestExchange>;
        std::thread worker(
            [&]
            {
                cobalt::this_thread::set_executor(context.get_executor());
                agrpc::register_coroutine_rpc_handler<Echo, CobaltTraits>(
                    context, service, [](Echo& rpc, Block& request) -> cobalt::task<void>
                    { co_await rpc.finish(request, grpc::Status::OK, cobalt::use_op); }, &completed);
                agrpc::register_coroutine_rpc_handler<Exchange, CobaltTraits>(
                    context, service,
                    [](Exchange& rpc) -> cobalt::task<void>
                    {
                        Block block;
                        while (co_await rpc.read(block, cobalt::use_op))
                            if (!(co_await rpc.write(block, cobalt::use_op)))
                                break;
                        co_await rpc.finish(grpc::Status::OK, cobalt::use_op);
                    },
                    &completed);
                context.run();
            });
        std::cout << port << std::endl;
        std::string stop;
        std::getline(std::cin, stop);
        instance->Shutdown(std::chrono::system_clock::now() + 250ms);
        worker.join();
    }

    cobalt::task<void> exercise(agrpc::GrpcContext& context, Probe::Stub& stub, std::string mode)
    {
        using Echo = agrpc::ClientRPC<&Probe::Stub::PrepareAsyncEcho>;
        grpc::ClientContext call;
        call.set_deadline(std::chrono::system_clock::now() + 10s);
        Block sent, received;
        sent.set_data("binary\0echo", 11);
        auto status = co_await Echo::request(context, stub, call, sent, received, cobalt::use_op);
        require(status.ok(), status.error_message());
        require(received.data() == sent.data(), "Unary response mismatch");

        using Exchange = agrpc::ClientRPC<&Probe::Stub::PrepareAsyncExchange>;
        Exchange rpc(context);
        rpc.context().set_deadline(std::chrono::system_clock::now() + 20s);
        require(co_await rpc.start(stub, cobalt::use_op), "Stream refused");
        for (int i = 0; i < 4; ++i)
        {
            sent.set_data(std::string(256 * 1024, static_cast<char>(i)));
            require(co_await rpc.write(sent, cobalt::use_op), "Stream write failed");
            require(co_await rpc.read(received, cobalt::use_op), "Missing block");
            require(received.data() == sent.data(), "Stream response mismatch");
        }
        if (mode == "cancel")
            rpc.context().TryCancel();
        else if (mode == "shutdown")
            std::cout << "in-flight" << std::endl;
        else
            require(co_await rpc.writes_done(cobalt::use_op), "Half-close failed");
        require(!(co_await rpc.read(received, cobalt::use_op)), "Unexpected extra block");
        status = co_await rpc.finish(cobalt::use_op);
        if (mode == "cancel")
            require(status.error_code() == grpc::StatusCode::CANCELLED, "Expected CANCELLED");
        else if (mode == "shutdown")
            require(status.error_code() == grpc::StatusCode::UNAVAILABLE ||
                        status.error_code() == grpc::StatusCode::CANCELLED,
                    "Expected shutdown");
        else
            require(status.ok(), status.error_message());
    }
} // namespace

int main(int argc, char** argv)
try
{
    if (argc == 4 && std::string_view(argv[1]) == "server")
        server(argv[2], argv[3]);
    else if ((argc == 5 || argc == 6) && std::string_view(argv[1]) == "client")
    {
        const std::string_view mode(argv[4]);
        require(mode == "normal" || mode == "cancel" || mode == "shutdown", "Unknown probe mode");
        grpc::ChannelArguments args;
        args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, argc == 6);
        if (argc == 6)
            args.SetString(GRPC_ARG_HTTP_PROXY, argv[5]);
        grpc::SslCredentialsOptions tls;
        tls.pem_root_certs = pem(argv[3]);
        auto stub =
            Probe::NewStub(grpc::CreateCustomChannel(argv[2], grpc::SslCredentials(tls), args));
        agrpc::GrpcContext context;
        cobalt::this_thread::set_executor(context.get_executor());
        std::exception_ptr failure;
        cobalt::spawn(context.get_executor(), exercise(context, *stub, argv[4]),
                      [&](std::exception_ptr error) { failure = error; });
        context.run();
        completed(failure);
    }
    else
        throw std::runtime_error("Expected server CERT KEY or client HOST:PORT CA "
                                 "normal|cancel|shutdown [HTTP_PROXY_URI]");
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
