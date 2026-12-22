#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Controller.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/core/http/Server.hpp"
#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <boost/cobalt/spawn.hpp>

#include <spdlog/spdlog.h>

namespace
{
    namespace repo = netdisk::repository;

    // Gate an actual login lookup inside the repository call, after work admission.
    struct QueryProbe
    {
            repo::UserStore users_;
            std::thread::id network_;

            auto findByName(std::string_view name) -> repo::User
            {
                if (std::this_thread::get_id() == network_)
                    throw std::logic_error("User query on the network thread");
                std::cout << "query pending" << std::endl;
                std::string signal;
                std::cin >> signal;
                return users_->findByName(name);
            }
            auto findById(std::int64_t id) -> repo::User { return users_->findById(id); }
            auto identity() const -> std::string { return users_->identity(); }
    };
} // namespace

// Run by http_workers.py. Hold the selected pool until the client writes to stdin.
auto main() -> int
{
    std::uint16_t port{};
    std::string pool;
    if (!(std::cin >> port >> pool) || port == 0 ||
        (pool != "file" && pool != "login" && pool != "query"))
    {
        return 1;
    }
    namespace nd = netdisk;
    auto database = nd::repository::openUserStore("users.db");
    if (pool == "query")
        database = pro::make_proxy<nd::repository::UserRepository, QueryProbe>(
            QueryProbe{std::move(database), std::this_thread::get_id()});
    nd::controller::security::UserAuthenticator users;
    nd::controller::http::security::AuthorizationManager authorization;
    std::latch release{1};
    boost::asio::io_context io;
    nd::core::work::WorkManager workers(io.get_executor());
    nd::core::http::Config config(port, 1, &database, &users, &authorization, workers);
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
    using nd::core::work::WorkKind;
    const auto slots = pool == "query" ? 0U : hold_files ? 2U : 1U;
    std::latch occupied(slots);
    auto hold = [&](unsigned index) -> boost::cobalt::task<void>
    {
        auto permit = co_await workers.acquire(hold_files ? WorkKind::file : WorkKind::login);
        permit.startProducer(
            [&, index]
            {
                occupied.count_down();
                if (index)
                    release.wait();
                else
                {
                    std::string signal;
                    std::cin >> signal;
                    release.count_down();
                }
            });
    };
    for (unsigned i = 0; i < slots; ++i)
        boost::cobalt::spawn(io, hold(i),
                             [](std::exception_ptr error)
                             {
                                 if (error)
                                     std::rethrow_exception(error);
                             });
    if (slots)
        io.poll();
    occupied.wait();
    server.prepare({boost::asio::ip::address_v6::loopback(), port});
    server.start([&io](std::exception_ptr) { io.stop(); });
    io.run();
}
