#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/UserRepository.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <boost/asio/ip/address.hpp>

namespace spdlog
{
    class logger;
}
namespace netdisk::server
{
    struct ServerOptions
    {
            boost::asio::ip::address listen_address_ = boost::asio::ip::address_v6::any();
            std::uint16_t http_port_{};
            boost::asio::ip::address http3_listen_address_ = boost::asio::ip::address_v6::any();
            std::optional<std::uint16_t> http3_port_;
            std::size_t http3_max_packet_{1452UZ};
            std::string http3_uso_{"auto"};
            boost::asio::ip::address grpc_listen_address_ = boost::asio::ip::address_v4::loopback();
            std::optional<std::uint16_t> grpc_port_;
            unsigned threads_ = std::max(1U, std::thread::hardware_concurrency());
            std::chrono::seconds shutdown_timeout_{30};
            core::work::WorkOptions work_;
            service::transfer::TransferLimits limits_;
            unsigned hello_bytes_{};
            bool tls_verify_peer_ = true;
            std::filesystem::path tls_cert_chain_;
            std::filesystem::path tls_private_key_;
            std::string resumable_upload_{"off"};
            std::string archive_resume_{"off"};
            std::string archive_receipts_{"memory"};
            bool allow_archive_links_{};
            std::string task_history_{"memory"};
            std::string upload_verification_{"stream"};
            utils::ssl::TrustStore trust_;
            void validate() const;
    };

    struct Dependencies
    {
            repository::UserStore& users_;
            std::shared_ptr<spdlog::logger> logger_;
    };

    class Server
    {
        public:
            enum class State : std::uint8_t
            {
                created,
                starting,
                running,
                draining,
                stopping,
                stopped,
                failed,
            };
            Server(ServerOptions options, Dependencies dependencies);
            // Single use. Keep the user store and logger alive until run() returns.
            void run();
            void requestStop() noexcept;
            auto trySetTransferLimits(service::transfer::TransferLimits limits) -> bool;
            auto trySetWorkMode(core::work::WorkMode mode) -> core::work::ModeChangeResult;
            [[nodiscard]] auto workStatistics() const -> core::work::WorkStatistics;
            [[nodiscard]] auto state() const noexcept -> State { return state_.load(); }

        private:
            void serve();
            void fail(std::exception_ptr failure);
            ServerOptions options_;
            Dependencies dependencies_;
            std::atomic<State> state_{State::created};
            std::atomic_bool stop_{};
            mutable std::mutex mutex_;
            core::work::WorkManager* workers_{};
            core::work::WorkStatistics final_stats_;
            std::exception_ptr failure_;
    };
} // namespace netdisk::server
