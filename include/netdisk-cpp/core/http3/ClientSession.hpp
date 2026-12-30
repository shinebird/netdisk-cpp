#pragma once

#include "netdisk-cpp/core/http3/Stats.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/cobalt/promise.hpp>

namespace netdisk::core::http3
{
    struct AltSvcH3Hint
    {
            bool clear_{false};
            std::uint16_t port_{443};
            std::uint32_t max_age_sec_{86400};
    };

    // Parses an RFC 7838 Alt-Svc header for a same-origin "h3" endpoint.
    [[nodiscard]] auto parseAltSvcH3(std::string_view header_value, std::uint16_t origin_port)
        -> std::optional<AltSvcH3Hint>;

    struct ClientTlsOptions
    {
            bool verify_peer_{true};
            utils::ssl::TrustStore trust_;
    };

    struct ResponseHeaders
    {
            unsigned status_code_{0};
            std::vector<std::pair<std::string, std::string>> headers_;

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

    class ClientSession;

    class ClientStreamHandle
    {
        public:
            struct State;

            ClientStreamHandle(std::shared_ptr<ClientSession> session,
                               std::shared_ptr<State> state) noexcept;
            ~ClientStreamHandle();

            ClientStreamHandle(ClientStreamHandle&&) noexcept = default;
            auto operator=(ClientStreamHandle&&) noexcept -> ClientStreamHandle& = default;
            ClientStreamHandle(const ClientStreamHandle&) = delete;
            auto operator=(const ClientStreamHandle&) -> ClientStreamHandle& = delete;

            // Waits for either a 1xx interim status (e.g. 100) or the final >= 200 status.
            [[nodiscard]] auto asyncReadInterim(std::stop_token stop = {})
                -> boost::cobalt::promise<unsigned>;
            [[nodiscard]] auto asyncReadHeaders(std::stop_token stop = {})
                -> boost::cobalt::promise<ResponseHeaders>;
            [[nodiscard]] auto asyncReadData(std::span<std::byte> out, std::stop_token stop = {})
                -> boost::cobalt::promise<std::size_t>;
            [[nodiscard]] auto asyncWriteData(std::span<const std::byte> data, bool eof,
                                              std::stop_token stop = {})
                -> boost::cobalt::promise<void>;
            auto submitTrailers(std::span<const std::pair<std::string, std::string>> trailers)
                -> void;
            [[nodiscard]] auto eof() const noexcept -> bool;
            auto close() noexcept -> void;

        private:
            std::shared_ptr<ClientSession> session_;
            std::shared_ptr<State> state_;
    };

    class ClientSession : public std::enable_shared_from_this<ClientSession>
    {
        public:
            struct Impl;

            [[nodiscard]] static auto
            connect(boost::asio::any_io_executor ex, const boost::asio::ip::udp::endpoint& peer,
                    std::string_view sni_host, const ClientTlsOptions& tls_opts,
                    std::chrono::milliseconds timeout = std::chrono::seconds(10),
                    std::stop_token stop = {}, std::size_t max_udp_payload = 1452UZ,
                    std::string_view uso_mode = "auto")
                -> boost::cobalt::promise<std::shared_ptr<ClientSession>>;

            ~ClientSession();

            ClientSession(const ClientSession&) = delete;
            auto operator=(const ClientSession&) -> ClientSession& = delete;

            [[nodiscard]] auto isAlive() const noexcept -> bool;
            [[nodiscard]] auto accepting() const noexcept -> bool;
            void retire() noexcept;
            auto waitForDrain(std::stop_token stop) -> boost::cobalt::promise<void>;
            auto waitForStreamCredit(std::stop_token stop = {}) -> boost::cobalt::promise<void>;
            [[nodiscard]] auto canAcceptNewStream() const noexcept -> bool;
            [[nodiscard]] auto sessionReused() const noexcept -> bool;
            [[nodiscard]] auto stats() const noexcept -> ConnectionStats;
            [[nodiscard]] auto
            openStream(std::string_view method, std::string_view authority, std::string_view path,
                       std::span<const std::pair<std::string, std::string>> headers,
                       std::string body = {}) -> std::shared_ptr<ClientStreamHandle>;
            [[nodiscard]] auto openStreamingStream(
                std::string_view method, std::string_view authority, std::string_view path,
                std::span<const std::pair<std::string, std::string>> headers,
                bool expect_trailers = false) -> std::shared_ptr<ClientStreamHandle>;
            auto close() noexcept -> void;

        private:
            friend class ClientStreamHandle;
            explicit ClientSession(std::unique_ptr<Impl> impl);
            auto onStreamDrained(std::int64_t sid) noexcept -> void;
            auto releaseClosedStreamCredit(std::uint64_t credit) noexcept -> void;
            auto cancelStream(std::int64_t sid) noexcept -> void;

            std::unique_ptr<Impl> impl_;
    };
} // namespace netdisk::core::http3
