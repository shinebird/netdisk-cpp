#include "netdisk-cpp/repository/generic/UserRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UserRepository.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <filesystem>
#include <stdexcept>

namespace netdisk::repository::sqlite
{
    auto UserRepository::findById(std::int64_t id) -> User
    {
        return queryUserById(id, &connection_);
    }

    auto UserRepository::findByName(std::string_view name) -> User
    {
        return queryUserByUsername(name, &connection_);
    }

    auto UserRepository::identity() const -> std::string
    {
        // Preserve the v1 uploads.db binding exactly, including the native file ID.
        const auto& bytes = connection_.filename();
        const auto path = std::filesystem::canonical(std::u8string(bytes.begin(), bytes.end()));
        const auto snapshot = utils::filesystem::uploadSnapshot(path, false);
        if (!snapshot)
            throw std::runtime_error("Unsafe user database identity");
        const auto name = path.u8string();
        return std::string(name.begin(), name.end()) + "|" + snapshot->identity_;
    }

    auto queryUserById(std::int64_t id, database::sqlite::Connection* connection) -> User
    {
        return ::netdisk::repository::queryUserById(id, connection);
    }

    auto queryUserByUsername(std::string_view username, database::sqlite::Connection* connection)
        -> User
    {
        return ::netdisk::repository::queryUserByUsername(username, connection);
    }
} // namespace netdisk::repository::sqlite
