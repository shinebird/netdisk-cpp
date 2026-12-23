#pragma once

#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"

#include <filesystem>
#include <vector>

#include <SQLiteCpp/SQLiteCpp.h>

namespace netdisk::repository::sqlite
{
    // Keep the network outside transactions. The transfer holds a per-task OS lock.
    class DownloadRepository
    {
            SQLite::Database db_;
            bool delta_{};

        public:
            static auto exists(const std::filesystem::path& directory) -> bool;
            DownloadRepository(const std::filesystem::path& directory, OpenMode mode);
            auto load(const std::string& task) -> DownloadRecord;
            auto list() -> std::vector<DownloadRecord>;
            void insert(const DownloadRecord& record);
            void save(const DownloadRecord& record);
            void erase(const std::string& task);
    };
} // namespace netdisk::repository::sqlite
