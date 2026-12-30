#include "Http3Lifecycle.hpp"
#include "../lib/service/http3/Session.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stop_token>
#include <thread>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace h3 = netdisk::core::http3;
    using namespace std::chrono_literals;

    void check(bool ok, const char* what)
    {
        if (!ok)
            throw std::runtime_error(what);
    }

    auto verify(std::shared_ptr<h3::ClientStreamHandle> stream) -> cobalt::task<void>
    {
        const auto hdr = co_await stream->asyncReadHeaders();
        check(hdr.status_code_ == 200U, "lifecycle status");
        std::array<std::byte, 512> buf{};
        std::size_t count = 0;
        while (auto n = co_await stream->asyncReadData(buf))
        {
            for (std::size_t i = 0; i < n; ++i)
                check(buf[i] == std::byte{'L'}, "lifecycle body");
            count += n;
        }
        check(count == 377, "lifecycle length");
        stream->close();
    }
} // namespace

auto testHttp3Lifecycle(const std::string& cert, const std::string& key,
                        const netdisk::utils::ssl::TrustStore& trust, unsigned limit, bool soak)
    -> cobalt::task<void>
{
    asio::io_context io;
    netdisk::core::work::WorkManager workers(io.get_executor(), {});
    netdisk::core::http::Config config(8443, 1, nullptr, nullptr, nullptr, workers);
    const std::string payload(377, 'L');
    h3::Server server(io.get_executor(), config, {.max_request_streams_ = limit});
    server.setAuthorizationHandler(
        [](const h3::Request&, netdisk::core::http::Config&, std::int64_t& owner)
        {
            owner = 1;
            return true;
        });
    auto respond = [&](h3::ResponseStream& response, const h3::Request& request,
                       const boost::urls::matches&, netdisk::core::http::Config&,
                       std::uint64_t) -> cobalt::task<void>
    {
        if (request.target_ == "/reset")
        {
            response.interrupt();
            co_return;
        }
        if (request.target_ == "/slow")
        {
            asio::steady_timer timer(co_await cobalt::this_coro::executor, 80ms);
            co_await timer.async_wait(cobalt::use_op);
            if (response.stopToken().stop_requested())
                co_return;
        }
        response.sendStaticBody(200U, "application/octet-stream", payload);
    };
    for (auto path : {"/ok", "/slow", "/reset"})
        server.addHandler("GET", path, respond);
    server.initSSL(cert, key);
    server.prepare({asio::ip::make_address("127.0.0.1"), 0});
    server.start([](std::exception_ptr) {});
    std::jthread thread([&] { io.run(); });
    std::shared_ptr<h3::ClientSession> session;
    const boost::scope::scope_exit cleanup(
        [&]
        {
            if (session)
                session->close();
            server.requestStop(std::chrono::steady_clock::now() + 2s);
            workers.requestStop();
            thread.join();
            workers.join();
        });
    const auto ex = co_await cobalt::this_coro::executor;
    const asio::ip::udp::endpoint peer(asio::ip::make_address("127.0.0.1"), server.port());
    session = co_await h3::ClientSession::connect(ex, peer, "127.0.0.1",
                                                  {.verify_peer_ = true, .trust_ = trust}, 5s);
    auto open = [&](std::string_view path)
    { return session->openStream("GET", "127.0.0.1", path, {}); };
    if (!soak)
    {
        std::vector<std::shared_ptr<h3::ClientStreamHandle>> busy;
        for (unsigned i = 0; i < limit; ++i)
            busy.push_back(open("/slow"));
        check(!session->canAcceptNewStream(), "quota was not exhausted");
        std::stop_source stop;
        asio::steady_timer interrupt(ex, 5ms);
        interrupt.async_wait(
            [stop](auto ec) mutable
            {
                if (!ec)
                    stop.request_stop();
            });
        bool cancelled = false;
        try
        {
            co_await session->waitForStreamCredit(stop.get_token());
        }
        catch (const boost::system::system_error& e)
        {
            cancelled = e.code() == asio::error::operation_aborted;
        }
        check(cancelled, "quota cancellation missed");
        for (auto& stream : busy)
            co_await verify(stream);
    }
    const auto start = std::chrono::steady_clock::now();
    unsigned iterations = 0;
    do
    {
        co_await session->waitForStreamCredit();
        check(session->canAcceptNewStream(), "session replaced or closed during reuse");
        if (iterations % 13 == 4)
        {
            auto reset = open("/reset");
            bool rejected = false;
            try
            {
                (void)co_await reset->asyncReadHeaders();
            }
            catch (const h3::Failure& e)
            {
                rejected = e.scope() == h3::FailureScope::stream;
            }
            check(rejected, "reset was not isolated");
            reset->close();
            co_await session->waitForStreamCredit();
        }
        co_await verify(open("/ok"));
        ++iterations;
        if (soak)
        {
            if (iterations % 200 == 0)
                std::cout << "requests=" << iterations << std::endl;
            asio::steady_timer pause(ex, 50ms);
            co_await pause.async_wait(cobalt::use_op);
        }
    }
    while (soak ? std::chrono::steady_clock::now() - start < 30min : iterations < 1000);
    co_await session->waitForStreamCredit();
    if (!soak && limit == 4)
    {
        // Independent handshakes must not strand data on the shared UDP listener.
        auto pending = open("/slow");
        auto connectAndVerify = [&]() -> cobalt::task<void>
        {
            auto peer_session = co_await h3::ClientSession::connect(
                ex, peer, "127.0.0.1", {.verify_peer_ = true, .trust_ = trust}, 5s);
            const boost::scope::scope_exit close([&] { peer_session->close(); });
            co_await verify(peer_session->openStream("GET", "127.0.0.1", "/ok", {}));
            peer_session->retire();
            co_await peer_session->waitForDrain({});
            check(!peer_session->isAlive(), "independent session did not drain");
        };
        co_await cobalt::join(connectAndVerify(), connectAndVerify(), connectAndVerify(),
                              connectAndVerify());
        co_await verify(pending);
        co_await session->waitForStreamCredit();
        co_await verify(open("/ok"));
        co_await session->waitForStreamCredit();
        std::cout << "PASS shared listener, concurrent handshakes and existing session reuse"
                  << std::endl;
    }
    auto slow = open("/slow");
    if (limit >= 4)
    {
        co_await session->waitForStreamCredit();
        auto cancelled = open("/slow");
        cancelled->close();
        co_await session->waitForStreamCredit();
        co_await verify(open("/ok"));
    }
    session->retire();
    check(!session->accepting(), "retired session accepted request");
    co_await verify(slow);
    co_await session->waitForDrain({});
    check(!session->isAlive(), "session did not drain");
    if (!soak && limit == 4)
    {
        using Session = netdisk::service::http3::Session;
        const auto pool = std::make_shared<Session>();
        netdisk::client::ClientOptions options;
        options.server_ = "https://127.0.0.1";
        options.trust_ = trust;
        const auto port = server.port();
        std::array<Session::Connection, 4> lanes;
        auto lane = [&](unsigned index) -> cobalt::task<void>
        {
            lanes[index] = co_await pool->ensureConnected(options, port);
            co_await verify(lanes[index]->openStream("GET", "127.0.0.1", "/ok", {}));
        };
        co_await cobalt::join(lane(0), lane(1), lane(2), lane(3));
        for (const auto& conn : lanes)
            check(conn == lanes.front(), "parallel handshakes were not coalesced");
        auto old = co_await pool->ensureConnected(options, port);
        auto pending = old->openStream("GET", "127.0.0.1", "/slow", {});
        old->retire();
        auto next = co_await pool->ensureConnected(options, port);
        check(next != old, "retired connection reused");
        auto in_flight = next->openStream("GET", "127.0.0.1", "/slow", {});
        next->retire();
        auto fresh = co_await pool->ensureConnected(options, port);
        check(!old->isAlive() && fresh != next, "exceeded drain limit");
        pool->invalidate(old);
        check(fresh == co_await pool->ensureConnected(options, port),
              "stale failure affected new session");
        co_await verify(pending);
        co_await verify(in_flight);
        co_await verify(fresh->openStream("GET", "127.0.0.1", "/ok", {}));
        std::cout << "PASS shared handshake, bounded drain and stale generation" << std::endl;
    }
    std::cout << "PASS HTTP/3 lifecycle limit=" << limit << " successful=" << iterations
              << std::endl;
}

// Loopback fixture for http3_fallback.py. Never enabled in the production listener.
auto runHttp3FaultServer(const char* cert, const char* key, std::string mode) -> int
{
    asio::io_context io;
    netdisk::core::work::WorkManager workers(io.get_executor(), {});
    netdisk::core::http::Config config(8443, 1, nullptr, nullptr, nullptr, workers);
    h3::Server server(io.get_executor(), config, {});
    server.setAuthorizationHandler(
        [](const h3::Request&, netdisk::core::http::Config&, std::int64_t& owner)
        {
            owner = 1;
            return true;
        });
    auto pem = [](const char* path)
    {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto respond = [&](h3::ResponseStream& response, const h3::Request& request,
                       const boost::urls::matches&, netdisk::core::http::Config&,
                       std::uint64_t) -> cobalt::task<void>
    {
        if (request.target_ == "/service/file/upload")
        {
            // Save the entire received body before deliberately losing the receipt.
            std::ofstream published("received.bin", std::ios::binary | std::ios::app);
            published << request.body_;
            published.close();
            check(published.good(), "test publication failed");
            std::cout << "published " << request.body_.size() << std::endl;
            response.interrupt();
        }
        else if (request.target_ == "/service/file/uploads/begin")
        {
            std::cout << "begin " << request.body_ << std::endl;
            response.interrupt();
        }
        else if (mode == "401" || mode == "403" || mode == "500")
            response.sendStaticBody(static_cast<unsigned>(std::stoul(mode)), "application/json",
                                    "{}");
        else if (mode == "malformed")
            response.sendStaticBody(200U, "application/json", "{");
        else if (mode == "reset")
            response.interrupt();
        else if (mode == "missing")
            response.sendStaticBody(200U, "application/json", R"({"version":1})");
        else
        {
            const auto body =
                R"({"version":1,"http3":{"version":1,"upload":true,"port":)" +
                std::to_string(server.port()) +
                R"(},"resumableUpload":{"checkpointBytes":8388608,"maxChunkBytes":262144,"crossProtocol":true}})";
            response.sendStaticBody(200U, "application/json", body);
        }
        co_return;
    };
    server.addHandler("GET", "/service/capabilities", respond);
    server.addHandler("GET", "/service/file/download", respond);
    server.addHandler("POST", "/service/file/upload", respond);
    server.addHandler("POST", "/service/file/uploads/begin", respond);
    server.initSSL(pem(cert), pem(key));
    server.prepare({asio::ip::make_address("127.0.0.1"), 0});
    server.start([](std::exception_ptr) {});
    std::cout << server.port() << std::endl;
    io.run();
    return 0;
}
