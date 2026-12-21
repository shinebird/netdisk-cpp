#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/repository/sqlite/UserRepository.hpp"

#include <utility>

namespace netdisk::service::session
{
    SessionService::SessionService(core::work::WorkManager& workers,
                                   repository::database::sqlite::Connection& database,
                                   Revoke revoke)
        : workers_(workers), database_(database), revoke_(std::move(revoke))
    {
    }

    void SessionService::onRevoke(Cleanup cleanup) { observers_.push_back(std::move(cleanup)); }

    auto SessionService::logout(std::int64_t owner, const std::string& token, Scope scope,
                                std::optional<std::string_view> password, std::stop_token stop)
        -> boost::cobalt::task<Result>
    {
        namespace work = core::work;
        std::optional<std::string> verified;
        if (scope == Scope::all)
        {
            if (!password || password->empty() || password->contains('\0'))
                co_return std::unexpected(Error::invalid);
            auto check = [&]() -> std::optional<std::string>
            {
                const auto user = repository::sqlite::queryUserById(owner, &database_);
                if (user.getId() != owner || user.getPassword() != *password)
                    return {};
                return user.getUsername();
            };
            verified = co_await work::run(workers_, work::WorkKind::login, check, stop);
            if (!verified)
                co_return std::unexpected(Error::denied);
        }
        else if (scope != Scope::current || password)
            co_return std::unexpected(Error::invalid);
        if (workers_.drainToken().stop_requested())
            throw work::WorkException(work::WorkError::stopping);
        if (stop.stop_requested())
            throw work::WorkException(work::WorkError::cancelled);
        const auto removed = revoke_(owner, token, verified);
        if (removed.empty())
            co_return std::unexpected(Error::expired);
        for (const auto& digest : removed)
            for (auto& observer : observers_)
                observer(owner, digest);
        co_return static_cast<std::uint32_t>(removed.size());
    }
} // namespace netdisk::service::session
