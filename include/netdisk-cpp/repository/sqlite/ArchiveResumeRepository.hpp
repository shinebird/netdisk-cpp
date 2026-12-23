#pragma once

#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UploadDatabase.hpp"

namespace netdisk::repository::sqlite
{
    class ArchiveResumeRepository
    {
            std::shared_ptr<UploadDatabase> shared_;
            std::unique_ptr<SQLite::Database> local_;
            std::mutex guard_;
            std::mutex& mutex_;
            SQLite::Database& db_;
            void initialize();
            auto rows() -> ResumeRows;

        public:
            explicit ArchiveResumeRepository(std::shared_ptr<UploadDatabase> server);
            explicit ArchiveResumeRepository(const std::filesystem::path& file);
            auto find(const ResumeKey&) -> std::optional<ArchiveResumeRecord>;
            auto list() -> ResumeRows;
            auto members(const ResumeKey&) -> Checkpoints;
            void save(ArchiveResumeRecord&, std::span<const ArchiveCheckpoint>, bool);
            void erase(const ArchiveResumeRecord&);
    };
} // namespace netdisk::repository::sqlite
