#include "netdisk-cpp/utils/compression/CompressConfig.hpp"

#include <fstream>
#include <stdexcept>
#include <tuple>

namespace netdisk::utils::compression
{
    namespace fs = std::filesystem;
    namespace
    {
        using Manifest =
            std::map<fs::path, std::tuple<fs::file_type, std::uintmax_t, fs::file_time_type>>;
        auto scan(const fs::path& source) -> Manifest
        {
            Manifest result;
            for (fs::recursive_directory_iterator it(source), end; it != end; ++it)
            {
                if (it->path() == archiveTemporaryRoot())
                {
                    it.disable_recursion_pending();
                    continue;
                }
                const auto status = it->symlink_status();
                if (fs::is_regular_file(status) || fs::is_directory(status))
                {
                    result.emplace(it->path().lexically_relative(source),
                                   std::tuple(status.type(),
                                              fs::is_regular_file(status) ? it->file_size() : 0,
                                              it->last_write_time()));
                }
            }
            return result;
        }
    } // namespace
    struct CompressConfig::Entry
    {
            std::mutex mutex_;
            Manifest manifest_;
            std::shared_ptr<TemporaryDirectory> storage_;
    };

    auto CompressConfig::prepareDirectory(const fs::path& directory) -> CachedArchive
    {
        const auto source = fs::canonical(directory);
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard lock(mutex_);
            std::erase_if(entries_, [](const auto& item) { return item.second.expired(); });
            auto& weak = entries_[source];
            entry = weak.lock();
            if (!entry)
            {
                entry = std::make_shared<Entry>();
                weak = entry;
            }
        }
        std::lock_guard lock(entry->mutex_);
        auto manifest = scan(source);
        if (!entry->storage_ || manifest != entry->manifest_)
        {
            auto storage = std::make_shared<TemporaryDirectory>(archiveTemporaryRoot());
            const auto path = storage->location() / "directory.7z";
            std::ofstream file(path, std::ios::binary);
            file.exceptions(std::ios::failbit | std::ios::badbit);
            writeArchive(source, *findProfile("7z", "zstd"), 2,
                         [&](std::span<const char> bytes) -> void
                         { file.write(bytes.data(), bytes.size()); });
            file.close();
            if (manifest != scan(source))
            {
                throw std::runtime_error("Directory changed while archiving");
            }
            entry->manifest_ = std::move(manifest);
            entry->storage_ = std::move(storage);
        }
        return {.storage_ = entry->storage_, .cache_entry_ = entry};
    }
} // namespace netdisk::utils::compression
