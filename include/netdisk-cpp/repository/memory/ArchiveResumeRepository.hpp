#pragma once

#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"

#include <map>
#include <mutex>

namespace netdisk::repository::memory
{
    class ArchiveResumeRepository
    {
            std::mutex mutex_;
            std::map<ResumeKey, ArchiveResumeRecord> rows_;
            std::map<ResumeKey, std::map<std::string, ArchiveCheckpoint>> files_;

        public:
            auto find(const ResumeKey&) -> std::optional<ArchiveResumeRecord>;
            auto list() -> ResumeRows;
            auto members(const ResumeKey&) -> Checkpoints;
            void save(ArchiveResumeRecord&, std::span<const ArchiveCheckpoint>, bool);
            void erase(const ArchiveResumeRecord&);
    };
} // namespace netdisk::repository::memory
