#pragma once

#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"

#include <filesystem>
#include <memory>

namespace netdisk::service::transfer
{
    // Hold a task lock through recovery, transfer and publication. SQLite locks are short lived.
    class DownloadJournal
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;

        public:
            DownloadJournal(const std::filesystem::path& directory, const std::string& task);
            ~DownloadJournal();
            auto load() -> repository::DownloadRecord;
            void insert(const repository::DownloadRecord& record);
            void save(const repository::DownloadRecord& record);
            void erase();
    };
} // namespace netdisk::service::transfer
