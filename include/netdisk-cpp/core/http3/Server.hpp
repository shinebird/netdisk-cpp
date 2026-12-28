#pragma once

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/utils/log/ExceptionReporter.hpp"
#include "netdisk-cpp/utils/url/Router.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/cobalt/task.hpp>

namespace spdlog
{
    class logger;
}

namespace netdisk::core::http3
{
    struct ServerOptions
    {
            std::size_t max_udp_payload_{1452UZ};
            std::string uso_mode_{"auto"}; // "auto", "on", "off"
            bool uso_latch_{true};
            bool bbr_{false};
    };

    struct Request
    {
            std::string method_;
            std::string authority_;
            std::string target_; // :path including query
            std::vector<std::pair<std::string, std::string>> headers_;
            std::string body_;
            bool body_too_large_{false};

            [[nodiscard]] auto header(std::string_view lower_name) const noexcept
                -> std::string_view
            {
                for (const auto& [k, v] : headers_)
                    if (k == lower_name)
                        return v;
                return {};
            }

            [[nodiscard]] auto headerCount(std::string_view lower_name) const noexcept
                -> std::size_t
            {
                std::size_t count = 0UZ;
                for (const auto& [k, v] : headers_)
                    if (k == lower_name)
                        ++count;
                return count;
            }
    };

    using Headers = std::vector<std::pair<std::string, std::string>>;

    class ResponseStream
    {
        public:
            struct Impl;

            explicit ResponseStream(std::shared_ptr<Impl> impl) noexcept;
            ~ResponseStream();

            ResponseStream(const ResponseStream&) = delete;
            auto operator=(const ResponseStream&) -> ResponseStream& = delete;
            ResponseStream(ResponseStream&&) noexcept = default;
            auto operator=(ResponseStream&&) noexcept -> ResponseStream& = default;

            std::int64_t user_id_{};

            [[nodiscard]] auto stopToken() const noexcept -> std::stop_token;
            [[nodiscard]] auto responseStarted() const noexcept -> bool;

            auto sendStaticBody(unsigned status, std::string_view content_type,
                                std::string_view body, const Headers& extra_headers = {}) -> void;

            auto errorReply(unsigned status, std::string_view message,
                            const Headers& extra_headers = {}) -> void;

            // Streams body bytes from `source` through an ACK-safe 2 MiB ring buffer.
            // Runs entirely on the HTTP/3 server strand with asynchronous DataSignal backpressure.
            auto sendStream(unsigned status, std::string_view content_type,
                            core::http::StreamSource source, std::optional<std::uint64_t> length,
                            const Headers& extra_headers = {}, std::stop_token stop = {})
                -> boost::cobalt::task<void>;

        private:
            std::shared_ptr<Impl> impl_;
    };

    using Handler = std::function<boost::cobalt::task<void>(
        ResponseStream&, const Request&, const boost::urls::matches&, core::http::Config&,
        std::uint64_t connection_id)>;

    using AuthorizationHandler =
        std::function<bool(const Request&, core::http::Config&, std::int64_t& owner)>;

    class Server
    {
        public:
            using Executor = boost::asio::io_context::executor_type;

            Server(Executor executor, core::http::Config& config, ServerOptions options = {});
            ~Server();

            Server(const Server&) = delete;
            auto operator=(const Server&) -> Server& = delete;
            Server(Server&&) = delete;
            auto operator=(Server&&) -> Server& = delete;

            static constexpr std::size_t default_body_limit = 1024UZ * 1024UZ;

            [[nodiscard]] auto getConfig() noexcept -> core::http::Config& { return config_; }
            [[nodiscard]] auto getExecutor() const noexcept -> Executor { return executor_; }
            [[nodiscard]] auto port() const noexcept -> std::uint16_t;

            void initSSL(std::string_view chain, std::string_view key);
            void addHandler(std::string_view method, std::string_view pattern, Handler handler,
                            std::size_t body_limit = default_body_limit);
            void setAuthorizationHandler(AuthorizationHandler handler);
            void setLogger(std::shared_ptr<spdlog::logger> logger);

            void prepare(const boost::asio::ip::udp::endpoint& endpoint);
            void start(std::function<void(std::exception_ptr)> on_error);
            void requestStop(std::chrono::steady_clock::time_point deadline);

        private:
            friend class ResponseStream;
            friend struct ServerConnState;
            struct Impl;

            Executor executor_;
            core::http::Config& config_;
            std::shared_ptr<Impl> impl_;
    };
} // namespace netdisk::core::http3
