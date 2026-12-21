#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <boost/cobalt/task.hpp>

namespace netdisk::repository::database::sqlite
{
    class Connection;
}

namespace netdisk::service::session
{
    enum class Scope : std::uint8_t
    {
        current,
        all
    };
    enum class Error : std::uint8_t
    {
        invalid,
        expired,
        denied
    };
    using Result = std::expected<std::uint32_t, Error>;

    class SessionService
    {
        public:
            using Revoke = std::function<std::vector<std::string>(
                std::int64_t, const std::string&, const std::optional<std::string>&)>;
            using Cleanup = std::function<void(std::int64_t, std::string_view)>;
            SessionService(core::work::WorkManager& workers,
                           repository::database::sqlite::Connection& database, Revoke revoke);
            // Set up observers before starting the listeners.
            void onRevoke(Cleanup cleanup);
            auto logout(std::int64_t owner, const std::string& token, Scope scope,
                        std::optional<std::string_view> password, std::stop_token stop)
                -> boost::cobalt::task<Result>;

        private:
            core::work::WorkManager& workers_;
            repository::database::sqlite::Connection& database_;
            Revoke revoke_;
            std::vector<Cleanup> observers_;
    };
} // namespace netdisk::service::session
