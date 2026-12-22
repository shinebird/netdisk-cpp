#include "netdisk-cpp/repository/memory/TransferTaskRepository.hpp"

#include <stdexcept>

namespace netdisk::repository::memory
{
    auto TransferTaskRepository::insert(TransferTaskRecord& row) -> bool
    {
        std::lock_guard lock(mutex_);
        expire(row.info_.created_);
        const Key key{row.owner_, row.info_.id_};
        if (rows_.contains(key))
            return false;
        row.sequence_ = ++sequence_;
        rows_.emplace(key, row);
        return true;
    }

    void TransferTaskRepository::save(TransferTaskRecord& row)
    {
        std::lock_guard lock(mutex_);
        auto it = rows_.find({row.owner_, row.info_.id_});
        if (it == rows_.end() || it->second.sequence_ != row.sequence_ ||
            it->second.revision_ != row.revision_)
            throw std::runtime_error("Stale transfer task");
        ++row.revision_;
        it->second = row;
        if (row.expires_)
            trim(row.owner_);
    }

    void TransferTaskRepository::purge(std::int64_t now)
    {
        std::lock_guard lock(mutex_);
        expire(now);
    }
} // namespace netdisk::repository::memory
