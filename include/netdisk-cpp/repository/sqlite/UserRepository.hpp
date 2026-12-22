#pragma once

#include "netdisk-cpp/repository/generic/User.hpp"
#include "netdisk-cpp/repository/sqlite/DataBaseConnection.hpp"

#include <string>
#include <string_view>

namespace netdisk::repository::sqlite
{
    class UserRepository
    {
            database::sqlite::Connection connection_;

        public:
            explicit UserRepository(std::string_view path) : connection_(path) {}
            auto findById(std::int64_t id) -> User;
            auto findByName(std::string_view name) -> User;
            auto identity() const -> std::string;
    };

    auto queryUserById(std::int64_t id, database::sqlite::Connection* connection) -> User;
    auto queryUserByUsername(std::string_view username, database::sqlite::Connection* connection)
        -> User;
} // namespace netdisk::repository::sqlite
