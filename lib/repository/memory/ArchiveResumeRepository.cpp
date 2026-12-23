#include "netdisk-cpp/repository/memory/ArchiveResumeRepository.hpp"

namespace netdisk::repository::memory
{
    auto ArchiveResumeRepository::find(const ResumeKey& k) -> std::optional<ArchiveResumeRecord>
    {
        std::lock_guard lock(mutex_);
        if (auto i = rows_.find(k); i != rows_.end())
            return i->second;
        return {};
    }
    auto ArchiveResumeRepository::list() -> ResumeRows
    {
        std::lock_guard lock(mutex_);
        ResumeRows result;
        for (auto& [key, r] : rows_)
            result.push_back(r);
        return result;
    }
    auto ArchiveResumeRepository::members(const ResumeKey& k) -> Checkpoints
    {
        std::lock_guard lock(mutex_);
        Checkpoints result;
        if (auto i = files_.find(k); i != files_.end())
            for (auto& [name, f] : i->second)
                result.push_back(f);
        return result;
    }
    void ArchiveResumeRepository::save(ArchiveResumeRecord& r,
                                       std::span<const ArchiveCheckpoint> batch, bool reset)
    {
        std::lock_guard lock(mutex_);
        auto i = rows_.find(r.key_);
        if ((i == rows_.end() ? 0 : i->second.revision_) != r.revision_)
            throw std::runtime_error("RESUME_BUSY");
        if (!r.revision_ || i->second.reserved_ < r.reserved_)
        {
            ResumeRows current;
            for (auto& [key, row] : rows_)
                current.push_back(row);
            checkReservation(r, current);
        }
        auto& files = files_[r.key_];
        if (reset)
            files.clear();
        for (auto& f : batch)
            files[f.name_] = f;
        ++r.revision_;
        rows_[r.key_] = r;
    }
    void ArchiveResumeRepository::erase(const ArchiveResumeRecord& r)
    {
        std::lock_guard lock(mutex_);
        if (rows_.at(r.key_).revision_ != r.revision_)
            throw std::runtime_error("RESUME_BUSY");
        rows_.erase(r.key_);
        files_.erase(r.key_);
    }
} // namespace netdisk::repository::memory
