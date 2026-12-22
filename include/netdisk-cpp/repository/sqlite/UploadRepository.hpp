#pragma once

#include "netdisk-cpp/repository/generic/UploadRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

#include <memory>
#include <optional>
#include <utility>

namespace netdisk::repository::sqlite
{
    class UploadRepository
    {
        public:
            explicit UploadRepository(std::shared_ptr<UploadDatabase> database)
                : database_(std::move(database))
            {
            }
            auto find(std::int64_t owner, const std::string& id) -> std::optional<UploadRecord>
            {
                return lookup(owner, id, false);
            }
            auto findByRequest(std::int64_t owner, const std::string& id)
                -> std::optional<UploadRecord>
            {
                return lookup(owner, id, true);
            }
            auto page(std::int64_t owner, const std::string& state, const std::string& after,
                      unsigned limit) -> UploadPage;
            auto pending(bool recovery, std::int64_t now) -> std::vector<UploadRecord>;
            auto fits(std::int64_t owner, std::uint64_t bytes, const UploadLimits& limits) -> bool;
            void insert(const UploadRecord& record);
            void save(const UploadRecord& record);
            void purge(std::int64_t now);

        private:
            std::shared_ptr<UploadDatabase> database_;
            auto lookup(std::int64_t owner, const std::string& id, bool request)
                -> std::optional<UploadRecord>;
    };
} // namespace netdisk::repository::sqlite
