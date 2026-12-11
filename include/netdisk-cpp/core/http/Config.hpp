#pragma once

#include "netdisk-cpp/core/http/config/CORS.hpp"

#include <cstdint>
#include <memory>

#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/thread_pool.hpp>

namespace netdisk
{
    namespace controller
    {
        namespace security
        {
            class UserAuthenticator;
        }
        namespace http::security
        {
            class AuthorizationManager;
        }
    } // namespace controller
    namespace utils::compression
    {
        class CompressConfig;
    }
    namespace utils::ssl
    {
        class ClientTLS;
    }
    namespace repository::database
    {
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
        namespace sqlite
        {
            class Connection;
        }
#endif
    } // namespace repository::database

    namespace core::http
    {
        class Config
        {
            public:
                Config(std::uint16_t port, std::uint64_t num_threads,
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
                       repository::database::sqlite::Connection* database_connection,
#endif
                       controller::security::UserAuthenticator* user_authenticator,
                       controller::http::security::AuthorizationManager* authorization_manager,
                       bool tls_verify_peer = true);
                ~Config();
                [[nodiscard]] auto getCORS() -> config::CORS&;
                [[nodiscard]] auto getPort() const -> std::uint16_t;
                [[nodiscard]] auto getNumThreads() const -> std::uint64_t;
                [[nodiscard]] auto getDatabaseConnection() const ->
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
                    repository::database::sqlite::Connection*;
#endif
                [[nodiscard]] auto getUserAuthenticator() const
                    -> controller::security::UserAuthenticator*;
                [[nodiscard]] auto getAuthorizationManager() const
                    -> controller::http::security::AuthorizationManager*;
                [[nodiscard]] auto getCompressConfig() const -> utils::compression::CompressConfig*;
                [[nodiscard]] auto getClientTLS() -> utils::ssl::ClientTLS&;
                using ExtractionSlots = boost::asio::experimental::concurrent_channel<void(
                    boost::system::error_code, bool)>;
                auto uploadSlots() -> ExtractionSlots& { return upload_slots_; }
                auto uploadWorkers() -> boost::asio::thread_pool& { return upload_workers_; }
                auto extractionSlots() -> ExtractionSlots& { return extraction_slots_; }
                static constexpr unsigned extraction_capacity = 2;
                auto extractionWorkers() -> boost::asio::thread_pool&
                {
                    return extraction_workers_;
                }
                [[nodiscard]] auto getFileExecutor() -> boost::asio::thread_pool::executor_type
                {
                    return file_workers_.get_executor();
                }
                [[nodiscard]] auto getLoginExecutor() -> boost::asio::thread_pool::executor_type
                {
                    return login_worker_.get_executor();
                }

            private:
                std::uint16_t port_;
                std::uint64_t num_threads_;
                config::CORS CORS_;
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
                repository::database::sqlite::Connection* database_connection_;
#endif
                controller::security::UserAuthenticator* user_authenticator_;
                controller::http::security::AuthorizationManager* authorization_manager_;
                std::unique_ptr<utils::compression::CompressConfig> compress_config_;
                std::unique_ptr<utils::ssl::ClientTLS> client_tls_;
                boost::asio::thread_pool extraction_workers_{extraction_capacity};
                ExtractionSlots extraction_slots_{extraction_workers_.get_executor(),
                                                  extraction_capacity};
                boost::asio::thread_pool upload_workers_{extraction_capacity};
                ExtractionSlots upload_slots_{upload_workers_.get_executor(), extraction_capacity};
                boost::asio::thread_pool file_workers_{2};
                boost::asio::thread_pool login_worker_{1};
        };
    } // namespace core::http

} // namespace netdisk
