#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/core/http/Server.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <oneapi/tbb/parallel_for.h>

#include <spdlog/spdlog.h>

namespace
{
    namespace core = netdisk::core::http;
    namespace http = boost::beast::http;
    namespace cobalt = boost::cobalt;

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
    if (argc != 2)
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
    core::Config config(port, 3, nullptr, nullptr, nullptr, workers);
    core::Server server(io.get_executor(), config);
    const auto logger = spdlog::default_logger()->clone("multi_logger");
    spdlog::register_logger(logger);
    server.setLogger(logger);
    server.setAuthorizationHandler(
        [](core::RequestView& request, core::Config&, std::int64_t&,
           netdisk::core::websocket::Identity*)
        {
            if (request->target() == "/auth")
            {
                throw std::runtime_error("test authorization failure");
            }
            return true;
        });
    server.addRequestHandler(http::verb::post, "/request", failRequest);
    server.addResponseHandler(http::verb::get, "/{path}", reply);
    server.addResponseHandler(http::verb::head, "/parallel", reply);
    server.initSSL();
    server.prepare({boost::asio::ip::address_v6::loopback(), port});
    server.start([&io](std::exception_ptr) { io.stop(); });
    std::jthread first([&io] { io.run(); }), second([&io] { io.run(); });
    io.run();
    return 0;
}
