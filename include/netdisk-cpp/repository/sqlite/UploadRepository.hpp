#pragma once

#include "netdisk-cpp/repository/generic/UploadRepository.hpp"

#include <filesystem>
#include <optional>

#include <SQLiteCpp/SQLiteCpp.h>

namespace netdisk::repository::sqlite
{
    // The session manager serializes operations. One exclusive connection per executable.
    class UploadRepository
    {
        public:
            UploadRepository(const std::filesystem::path& path, const std::string& users);
            auto find(std::int64_t owner, const std::string& id, bool request = false)
                -> std::optional<UploadRecord>;
            auto page(std::int64_t owner, const std::string& state, const std::string& after,
                      unsigned limit) -> UploadPage;
            auto pending(bool recovery, std::int64_t now) -> std::vector<UploadRecord>;
            auto fits(std::int64_t owner, std::uint64_t bytes) -> bool;
            void insert(const UploadRecord& record);
            void save(const UploadRecord& record);
            void purge(std::int64_t now);

        private:
            SQLite::Database db_;
    };
} // namespace netdisk::repository::sqlite
