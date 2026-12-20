#include "netdisk-cpp/server/Server.hpp"
#include "netdisk-cpp/repository/sqlite/DataBaseConnection.hpp"

#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <thread>

#include <spdlog/spdlog.h>

auto main() -> int
{
    using netdisk::server::Server;
    using namespace std::chrono_literals;
    netdisk::server::ServerOptions options;
    options.listen_address_ = boost::asio::ip::address_v4::loopback();
    options.tls_cert_chain_ = "grpc-test-cert.pem";
    options.tls_private_key_ = "grpc-test-key.pem";
    options.shutdown_timeout_ = 1s;
    std::uint16_t rpc{};
    if (!(std::cin >> options.http_port_ >> rpc >> options.threads_))
    {
        return 1;
    }
    if (rpc)
    {
        options.grpc_port_ = rpc;
    }
    netdisk::repository::database::sqlite::Connection db("users.db");
    auto logger = spdlog::default_logger()->clone("multi_logger");
    logger->set_level(spdlog::level::err);
    spdlog::register_logger(logger);
    Server early(options, {db, logger});
    early.requestStop();
    early.run();
    if (early.state() != Server::State::stopped)
    {
        return 1;
    }
    Server server(options, {db, logger});
    std::jthread control(
        [&]
        {
            while (server.state() == Server::State::created ||
                   server.state() == Server::State::starting)
            {
                std::this_thread::sleep_for(1ms);
            }
            if (server.state() != Server::State::running)
            {
                return;
            }
            std::cout << "ready" << std::endl;
            std::string command;
            if (std::cin >> command && command == "signal")
            {
                std::raise(SIGINT);
                return;
            }
            std::jthread concurrent([&] { server.requestStop(); });
            server.requestStop();
            server.requestStop();
        });
    try
    {
        server.run();
        if (server.state() != Server::State::stopped)
        {
            return 1;
        }
        try
        {
            server.run();
            return 1;
        }
        catch (const std::logic_error&)
        {
            return server.state() == Server::State::stopped ? 0 : 1;
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << std::endl;
        return 1;
    }
    return 0;
}
