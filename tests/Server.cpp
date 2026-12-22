#include "netdisk-cpp/server/Server.hpp"
#include "netdisk-cpp/repository/generic/Repository.hpp"

#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <spdlog/spdlog.h>

auto main(int argc, char* argv[]) -> int
{
    using netdisk::server::Server;
    using namespace std::chrono_literals;
    netdisk::server::ServerOptions options;
    options.listen_address_ = boost::asio::ip::address_v4::loopback();
    options.tls_cert_chain_ = "grpc-test-cert.pem";
    options.tls_private_key_ = "grpc-test-key.pem";
    options.shutdown_timeout_ = 1s;
    if (argc == 2 && std::string_view(argv[1]) == "--resumable-upload")
        options.resumable_upload_ = "http";
    if (argc == 2 && std::string_view(argv[1]) == "--archive-receipts")
        options.archive_receipts_ = "sqlite";
    if (argc == 2 && std::string_view(argv[1]) == "--task-history")
        options.task_history_ = "sqlite";
    std::uint16_t rpc{};
    if (!(std::cin >> options.http_port_ >> rpc >> options.threads_))
    {
        return 1;
    }
    if (rpc)
    {
        options.grpc_port_ = rpc;
    }
    auto db = netdisk::repository::openUserStore("users.db");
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
            using namespace netdisk::core::work;
            while (std::cin >> command)
            {
                if (command == "mode")
                {
                    std::string mode;
                    std::cin >> mode;
                    auto result = server.trySetWorkMode(parseWorkMode(mode));
                    switch (result)
                    {
                    case ModeChangeResult::applied:
                        std::cout << "applied";
                        break;
                    case ModeChangeResult::unchanged:
                        std::cout << "unchanged";
                        break;
                    case ModeChangeResult::busy:
                        std::cout << "busy";
                        break;
                    case ModeChangeResult::stopping:
                        std::cout << "stopping";
                        break;
                    }
                    std::cout << std::endl;
                }
                else if (command == "peer")
                {
                    auto other = options;
                    other.grpc_port_.reset();
                    std::cin >> other.http_port_;
                    other.work_.mode_ = WorkMode::compact;
                    auto second_db = netdisk::repository::openUserStore("peer.db");
                    Server peer(other, {second_db, logger});
                    std::jthread thread(
                        [&]
                        {
                            try
                            {
                                peer.run();
                            }
                            catch (const std::exception& error)
                            {
                                std::cerr << error.what() << std::endl;
                            }
                        });
                    while (peer.state() == Server::State::created ||
                           peer.state() == Server::State::starting)
                        std::this_thread::sleep_for(1ms);
                    const auto first = server.workStatistics();
                    const bool independent =
                        peer.state() == Server::State::running &&
                        peer.workStatistics().general_.threads_ == 1 &&
                        peer.trySetWorkMode(WorkMode::shared) == ModeChangeResult::applied &&
                        server.workStatistics().mode_ == first.mode_ &&
                        server.workStatistics().mode_changes_ == first.mode_changes_;
                    peer.requestStop();
                    thread.join();
                    std::cout << (independent && peer.state() == Server::State::stopped &&
                                          server.state() == Server::State::running
                                      ? "independent"
                                      : "failed")
                              << std::endl;
                }
                else if (command == "stats")
                {
                    const auto s = server.workStatistics();
                    std::cout << modeName(s.mode_) << ' ' << s.general_.target_ << ' '
                              << s.general_.threads_ << ' ' << s.shared_tasks_ << ' '
                              << s.archive_.running_ << ' ' << s.archive_.waiting_ << ' '
                              << s.mode_changes_ << std::endl;
                }
                else
                    break;
            }
            if (command == "signal")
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
        const auto s = server.workStatistics();
        for (const auto& pool : {s.general_, s.upload_, s.extraction_, s.archive_, s.login_})
            if (pool.threads_ || pool.running_ || pool.queued_ || pool.waiting_ ||
                pool.submitted_ != pool.completed_ + pool.cancelled_ + pool.failed_)
                return 1;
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
