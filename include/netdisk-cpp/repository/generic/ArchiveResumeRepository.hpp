#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <proxy/proxy.h>

namespace netdisk::repository
{
    struct ResumeKey
    {
            std::int64_t owner_{};
            std::string id_, role_;
            auto operator<=>(const ResumeKey&) const = default;
    };
    struct ArchiveCheckpoint
    {
            std::string name_, stage_, identity_, digest_, parent_;
            std::int64_t size_{};
    };
    struct ArchiveResumeRecord
    {
            ResumeKey key_;
            std::int64_t revision_{}, generation_{}, expires_{}, files_{}, bytes_{}, reserved_{};
            std::string state_, manifest_, root_, recipe_, receipt_, attempt_;
    };
    using ResumeRows = std::vector<ArchiveResumeRecord>;
    using Checkpoints = std::vector<ArchiveCheckpoint>;
    inline bool retainedSession(const ArchiveResumeRecord& r)
    {
        return r.state_ != "ABORTED" && r.state_ != "EXPIRED" && r.state_ != "COMMITTED" &&
               r.state_ != "FAILED";
    }
    inline void checkReservation(const ArchiveResumeRecord& r, const ResumeRows& current)
    {
        if (r.reserved_ < 0 || r.reserved_ > (64LL << 30))
            throw std::runtime_error("ARCHIVE_QUOTA");
        std::int64_t owner = r.reserved_, total = owner;
        unsigned per = 1, count = 1;
        for (auto& row : current)
        {
            if (!retainedSession(row) || row.key_.role_ != r.key_.role_ || row.key_ == r.key_)
                continue;
            if (++count > 64 || (total += row.reserved_) > (256LL << 30))
                throw std::runtime_error("ARCHIVE_QUOTA");
            if (row.key_.owner_ == r.key_.owner_ &&
                (++per > 8 || (owner += row.reserved_) > (64LL << 30)))
                throw std::runtime_error("ARCHIVE_QUOTA");
        }
    }
    PRO_DEF_MEM_DISPATCH(ResumeFind, find);
    PRO_DEF_MEM_DISPATCH(ResumeList, list);
    PRO_DEF_MEM_DISPATCH(ResumeMembers, members);
    PRO_DEF_MEM_DISPATCH(ResumeSave, save);
    PRO_DEF_MEM_DISPATCH(ResumeErase, erase);
    struct ArchiveResumeRepository
        : pro::facade_builder::add_convention<
              ResumeFind, std::optional<ArchiveResumeRecord>(
                              const ResumeKey&)>::add_convention<ResumeList, ResumeRows()>::
              add_convention<ResumeMembers, Checkpoints(const ResumeKey&)>::add_convention<
                  ResumeSave, void(ArchiveResumeRecord&, std::span<const ArchiveCheckpoint>,
                                   bool)>::add_convention<ResumeErase,
                                                          void(const ArchiveResumeRecord&)>::build
    {
    };
    using ArchiveResumeStore = std::shared_ptr<pro::proxy<ArchiveResumeRepository>>;
} // namespace netdisk::repository
