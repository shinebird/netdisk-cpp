#pragma once

#include "netdisk-cpp/repository/generic/UploadRepository.hpp"

#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

#include <optional>

namespace netdisk::repository::sqlite
{
    class UploadRepository
    {
        public:
            explicit UploadRepository(UploadDatabase& database) : database_(database) {}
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
            UploadDatabase& database_;
    };
} // namespace netdisk::repository::sqlite
