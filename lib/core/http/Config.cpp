#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

namespace netdisk::core::http
{
    Config::Config(std::uint16_t port, std::uint64_t num_threads,
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
                   repository::database::sqlite::Connection* database_connection,
#endif
                   controller::security::UserAuthenticator* user_authenticator,
                   controller::http::security::AuthorizationManager* authorization_manager,
                   bool tls_verify_peer)
        : port_(port), num_threads_(num_threads), database_connection_(database_connection),
          user_authenticator_(user_authenticator), authorization_manager_(authorization_manager),
          compress_config_(std::make_unique<utils::compression::CompressConfig>()),
          client_tls_(std::make_unique<utils::ssl::ClientTLS>(tls_verify_peer))
    {
        for (unsigned i = 0; i < extraction_capacity; ++i)
        {
            extraction_slots_.try_send(boost::system::error_code{}, true);
            upload_slots_.try_send(boost::system::error_code{}, true);
        }
    }

    Config::~Config() = default;

    auto Config::getClientTLS() -> utils::ssl::ClientTLS& { return *client_tls_; }

    auto Config::getCORS() -> config::CORS& { return this->CORS_; }

    auto Config::getPort() const -> std::uint16_t { return this->port_; }

    auto Config::getNumThreads() const -> std::uint64_t { return this->num_threads_; }

    auto Config::getDatabaseConnection() const ->
#ifdef NETDISK_REPOSITORY_DATABASE_SQLITE
        repository::database::sqlite::Connection*
#endif

    {
        return this->database_connection_;
    }

    auto Config::getUserAuthenticator() const -> controller::security::UserAuthenticator*
    {
        return this->user_authenticator_;
    }

    auto Config::getAuthorizationManager() const
        -> controller::http::security::AuthorizationManager*
    {
        return this->authorization_manager_;
    }

    auto Config::getCompressConfig() const -> utils::compression::CompressConfig*
    {
        return compress_config_.get();
    }
} // namespace netdisk::core::http
