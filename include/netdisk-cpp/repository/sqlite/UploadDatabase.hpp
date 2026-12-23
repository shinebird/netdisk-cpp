#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include <SQLiteCpp/SQLiteCpp.h>

namespace netdisk::repository::sqlite
{
    class TransferTaskRepository;
    class ArchiveResumeRepository;
    class UploadRepository;
    class ArchiveReceiptRepository;

    // One exclusive uploads.db connection per server. Serialize entire operations,
    // including statement lifetimes and any transaction spanning multiple statements.
    class UploadDatabase
    {
        public:
            UploadDatabase(const std::filesystem::path& path, const std::string& users);

        private:
            friend class UploadRepository;
            friend class ArchiveResumeRepository;
            friend class TransferTaskRepository;
            friend class ArchiveReceiptRepository;
            std::mutex mutex_;
            SQLite::Database db_;
    };
} // namespace netdisk::repository::sqlite
