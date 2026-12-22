#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/core/http/Server.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <oneapi/tbb/parallel_for.h>

#include <spdlog/sinks/sink.h>
#include <spdlog/spdlog.h>

namespace
{
    namespace core = netdisk::core::http;
    namespace http = boost::beast::http;
    namespace cobalt = boost::cobalt;

    // Only the exception consumer enters this sink. The test controls it independently of io.
    class GatedSink final : public spdlog::sinks::sink
    {
        public:
            std::latch release_{1};

            void log(const spdlog::details::log_msg& message) override
            {
                const std::string_view text(message.payload.data(), message.payload.size());
                if (message.level == spdlog::level::warn)
                {
                    if (text.starts_with("Dropped "))
                        std::cout << text << std::endl;
                    return;
                }
                if (!text.starts_with("HTTP request: "))
                    return;
                if (++reports_ == 1)
                {
                    std::cout << "blocked " << text.substr(0, text.find('\n')) << std::endl;
                    release_.wait();
                    throw std::runtime_error("test log sink failure");
                }
                if (reports_ == 2)
                    std::cout << "recovered" << std::endl;
            }

            void flush() override {}
            void set_pattern(const std::string&) override {}
            void set_formatter(std::unique_ptr<spdlog::formatter>) override {}

        private:
            unsigned reports_{};
    };

    auto failRequest(http::request_parser<http::empty_body>& parser, core::SSLSocketType& stream,
                     boost::beast::flat_buffer& buffer, const boost::urls::matches&, core::Config&,
                     std::uint64_t, std::any&) -> cobalt::task<core::Request>
    {
        co_await netdisk::controller::http::request::internal::defaultHandler<http::string_body>(
            parser, stream, buffer);
        throw std::runtime_error("test request failure after parser move");
    }

    auto reply(core::Connection& connection, const boost::urls::matches&, core::Config& config,
               std::uint64_t, std::any&) -> cobalt::task<void>
    {
        const auto target = connection.getRequestProxy()->target();
        if (target == "/parallel")
        {
            oneapi::tbb::parallel_for(std::size_t{0}, std::size_t{32},
                                      [](std::size_t index)
                                      {
                                          if (index == 7)
                                          {
                                              throw std::runtime_error("test parallel failure");
                                          }
                                      });
        }
        if (target == "/partial")
        {
            auto source = [first = true](std::span<char> block) mutable -> cobalt::task<std::size_t>
            {
                if (!std::exchange(first, false))
                {
                    throw std::runtime_error("test stream failure");
                }
                block.front() = 'x';
                co_return 1;
            };
            co_return co_await connection.streamReply(http::status::ok, std::move(source),
                                                      std::nullopt, "application/octet-stream",
                                                      config);
        }
        static constexpr std::array binary{'A', '\0', 'B'};
        static constexpr std::array plain{'O', 'K'};
        std::string_view body{plain};
        if (target == "/binary")
        {
            body = std::string_view{binary};
        }
        if (target == "/empty")
        {
            body = {};
        }
        const auto size = target == "/length" ? body.size() + 1 : body.size();
        co_await connection.staticBodyReplyWithETag(http::status::ok, body, size,
                                                    "application/octet-stream",
                                                    body.empty() ? "" : "test-tag", config);
    }
} // namespace

auto main(int argc, char** argv) -> int
{
    const bool gated = argc == 3 && std::string_view(argv[2]) == "--slow-log";
    if (argc != 2 && !gated)
    {
        return 1;
    }
    std::uint16_t port{};
    const std::string_view argument{argv[1]};
    const auto [end, error] =
        std::from_chars(argument.data(), argument.data() + argument.size(), port);
    if (error != std::errc{} || end != argument.data() + argument.size() || !port)
    {
        return 1;
    }

    boost::asio::io_context io;
    netdisk::core::work::WorkManager workers(io.get_executor());
    const unsigned threads = gated ? 1 : 3;
    core::Config config(port, threads, nullptr, nullptr, nullptr, workers);
    core::Server server(io.get_executor(), config);
    const auto logger = spdlog::default_logger()->clone("multi_logger");
    std::shared_ptr<GatedSink> sink;
    if (gated)
    {
        sink = std::make_shared<GatedSink>();
        logger->sinks() = {sink};
        logger->set_level(spdlog::level::warn);
        logger->set_error_handler([](const std::string&)
                                  { std::cout << "sink failed" << std::endl; });
    }
    spdlog::register_logger(logger);
    server.setLogger(logger);
    server.setAuthorizationHandler(
        [](core::RequestView& request, core::Config&, std::int64_t& user,
           netdisk::core::websocket::Identity*)
        {
            if (request->target() == "/auth")
            {
                throw std::runtime_error("test authorization failure");
            }
            user = 1;
            return request->target() != "/denied";
        });
    server.addWebsocketHandler("/upgrade",
                               [](netdisk::core::websocket::Socket&,
                                  const netdisk::core::websocket::Identity&) -> cobalt::task<void>
                               { throw std::runtime_error("test failure after upgrade"); });
    server.addRequestHandler(http::verb::post, "/request", failRequest);
    server.addResponseHandler(http::verb::get, "/{path}", reply);
    server.addResponseHandler(http::verb::head, "/parallel", reply);
    server.initSSL();
    server.prepare({boost::asio::ip::address_v6::loopback(), port});
    server.start([&io](std::exception_ptr) { io.stop(); });
    std::jthread control;
    if (gated)
        control = std::jthread(
            [&]
            {
                std::string command;
                std::cin >> command;
                sink->release_.count_down();
                if (command == "release")
                    std::cin >> command;
                server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(1));
            });
    std::vector<std::jthread> group;
    for (unsigned i = 1; i < threads; ++i)
        group.emplace_back([&io] { io.run(); });
    io.run();
    return 0;
}
