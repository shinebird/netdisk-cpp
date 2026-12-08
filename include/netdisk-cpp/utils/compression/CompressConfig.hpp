#pragma once

#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <map>
#include <memory>
#include <mutex>

#include <boost/asio/thread_pool.hpp>

namespace netdisk::utils::compression
{
    struct CachedArchive
    {
            std::shared_ptr<TemporaryDirectory> storage_;
            std::shared_ptr<void> cache_entry_;
            auto path() const -> std::filesystem::path
            {
                return storage_->location() / "directory.7z";
            }
    };

    class CompressConfig
    {
        public:
            auto workers() -> boost::asio::thread_pool& { return workers_; }
            auto prepareDirectory(const std::filesystem::path& directory) -> CachedArchive;

        private:
            struct Entry;
            std::mutex mutex_;
            std::map<std::filesystem::path, std::weak_ptr<Entry>> entries_;
            boost::asio::thread_pool workers_{4};
    };
} // namespace netdisk::utils::compression
