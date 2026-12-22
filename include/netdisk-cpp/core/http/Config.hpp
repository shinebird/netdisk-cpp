#pragma once

#include "netdisk-cpp/core/http/config/CORS.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <cstdint>
#include <memory>

namespace netdisk
{
    namespace service::session
    {
        class SessionService;
    }
    namespace service::transfer
    {
        class TransferTaskService;
        class UploadService;
        class BatchDownloadService;
    } // namespace service::transfer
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
                       work::WorkManager& workers, bool tls_verify_peer = true,
                       const utils::ssl::TrustStore& trust = {});
                ~Config();
                service::transfer::TransferTaskService* tasks_{};
                service::transfer::UploadService* uploads_{};
                service::transfer::BatchDownloadService* batches_{};
                service::session::SessionService* sessions_{};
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
                [[nodiscard]] auto workers() const noexcept -> work::WorkManager&
                {
                    return workers_;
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
                work::WorkManager& workers_;
        };
    } // namespace core::http

} // namespace netdisk
