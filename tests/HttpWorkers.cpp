#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Controller.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/core/http/Server.hpp"
#include "netdisk-cpp/repository/sqlite/DataBaseConnection.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <string>

#include <boost/asio/execution/occupancy.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/query.hpp>

#include <spdlog/spdlog.h>

// Run by http_workers.py. Hold the selected pool until the client writes to stdin.
auto main() -> int
{
    std::uint16_t port{};
    std::string pool;
    if (!(std::cin >> port >> pool) || port == 0 || (pool != "file" && pool != "login"))
    {
        return 1;
    }
    namespace nd = netdisk;
    nd::repository::database::sqlite::Connection database("users.db");
    nd::controller::security::UserAuthenticator users;
    nd::controller::http::security::AuthorizationManager authorization;
    std::latch release{1};
    boost::asio::io_context io;
    nd::core::http::Config config(port, 1, &database, &users, &authorization);
    nd::core::http::Server server(io.get_executor(), config);
    const auto receipts =
        std::make_shared<nd::service::http::BatchUploadReceipts>(server.getExecutor());
    nd::controller::http::registerAll(server, receipts);
    const auto logger = spdlog::default_logger()->clone("multi_logger");
    logger->set_pattern("%v");
    logger->flush_on(spdlog::level::info);
    spdlog::register_logger(logger);
    server.setLogger(logger);
    server.initSSL();
    const bool hold_files = pool == "file";
    const auto executor =
        hold_files ? server.getConfig().getFileExecutor() : server.getConfig().getLoginExecutor();
    const auto slots = boost::asio::query(executor, boost::asio::execution::occupancy);
    std::latch occupied(static_cast<std::ptrdiff_t>(slots));
    for (std::size_t i = 1; i < slots; ++i)
    {
        boost::asio::post(executor,
                          [&release, &occupied] -> void
                          {
                              occupied.count_down();
                              release.wait();
                          });
    }
    boost::asio::post(executor,
                      [&release, &occupied] -> void
                      {
                          occupied.count_down();
                          std::string signal;
                          std::cin >> signal;
                          release.count_down();
                      });
    occupied.wait();
    server.prepare({boost::asio::ip::address_v6::loopback(), port});
    server.start([&io](std::exception_ptr) { io.stop(); });
    io.run();
}
