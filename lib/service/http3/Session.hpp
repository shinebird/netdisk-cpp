#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"

#include <cstdint>
#include <memory>
#include <optional>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::http3
{
    // Shared by the lanes of one authenticated command on its application executor.
    class Session : public std::enable_shared_from_this<Session>
    {
        public:
            using Connection = std::shared_ptr<core::http3::ClientSession>;
            using Port = std::optional<std::uint16_t>;

            Session() = default;
            ~Session();
            Session(const Session&) = delete;
            auto operator=(const Session&) -> Session& = delete;

            auto discover(const client::ClientOptions& options, const std::string& token,
                          bool upload) -> boost::cobalt::task<Port>;
            auto ensureConnected(const client::ClientOptions& options, std::uint16_t port)
                -> boost::cobalt::task<Connection>;
            [[nodiscard]] auto reusable() const noexcept -> bool;
            void invalidate(const Connection& failed) noexcept;

        private:
            struct Flight;
            auto connect(client::ClientOptions options, std::uint16_t port)
                -> boost::cobalt::task<void>;
            auto probe(client::ClientOptions options, std::string token, bool upload)
                -> boost::cobalt::task<void>;
            Connection conn_;
            Connection draining_;
            std::uint16_t port_{};
            std::shared_ptr<Flight> connecting_;
            std::shared_ptr<Flight> discovery_;
            Port discovered_;
    };
    auto probeUploadPort(const client::ClientOptions& options, const std::string& token,
                         Session& session) -> boost::cobalt::task<Session::Port>;
} // namespace netdisk::service::http3
