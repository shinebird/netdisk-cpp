#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <stdexcept>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/stat.h>
#endif

namespace netdisk::service::transfer
{
    void accumulate(std::uint64_t& total, std::uint64_t n)
    {
        if (n > UINT64_MAX - total)
            throw std::overflow_error("Transfer estimate overflow");
        total += n;
    }
    void StorageEstimate::stage(std::uint64_t size, std::uint64_t existing, bool reclaim)
    {
        accumulate(planned_write_bytes_, size);
        accumulate(replaced_bytes_, existing);
        largest_staging_bytes_ = std::max(largest_staging_bytes_, size);
        conservative_free_bytes_ = planned_write_bytes_;
        // A replaced file only releases its allocation after staging the new one.
        auto used = std::min(credit_, size);
        credit_ -= used;
        accumulate(growth_, size - used);
        minimum_free_bytes_ = std::max(minimum_free_bytes_, growth_);
        if (reclaim)
        {
            auto reduction = std::min(growth_, existing);
            growth_ -= reduction;
            accumulate(credit_, existing - reduction);
        }
    }
    void DeltaEstimate::validate() const
    {
        auto n = logical_bytes_;
        for (auto bytes :
             {reused_file_bytes_, reused_block_bytes_, literal_bytes_, full_transfer_bytes_})
        {
            if (bytes > n)
                throw std::invalid_argument("Inconsistent delta bytes");
            n -= bytes;
        }
        auto& s = storage_;
        if (n || estimated_payload_bytes_ != literal_bytes_ + full_transfer_bytes_ ||
            estimated_saving_bytes_ != logical_bytes_ - estimated_payload_bytes_ ||
            s.planned_write_bytes_ != logical_bytes_ - reused_file_bytes_ ||
            s.largest_staging_bytes_ > s.planned_write_bytes_ ||
            s.minimum_free_bytes_ > s.conservative_free_bytes_ ||
            s.conservative_free_bytes_ != s.planned_write_bytes_ ||
            fallback_files_ > full_transfer_files_)
            throw std::invalid_argument("Invalid delta estimate");
    }
    auto inspectSpace(std::filesystem::path dir) -> std::optional<std::uint64_t>
    {
        namespace fs = std::filesystem;
        if (!dir.is_absolute())
            throw std::invalid_argument("Expected absolute path");
        auto parent = dir.root_path();
        bool missing = false;
        for (const auto& part : dir.relative_path())
        {
            if (part.empty() || part == ".")
                continue;
            if (!utils::filesystem::validUploadFileName(part))
                throw std::invalid_argument("Invalid destination");
            if (missing)
                continue;
            auto next = parent / part;
            auto type = fs::symlink_status(next);
            if (!fs::exists(type))
            {
                missing = true;
                continue;
            }
            if (!fs::is_directory(type) || fs::canonical(next) != next)
                throw std::invalid_argument("Destination type conflict");
            parent = next;
        }
        std::error_code ec;
        auto s = fs::space(parent, ec);
        if (ec || s.available == static_cast<std::uintmax_t>(-1))
            return {};
        return s.available;
    }
    void StoragePlanner::stage(const std::filesystem::path& directory, std::uint64_t size,
                               std::uint64_t old, bool reclaim)
    {
        namespace fs = std::filesystem;
        auto i = parents_.find(directory);
        if (i == parents_.end())
        {
            auto parent = directory;
            while (!fs::exists(parent))
            {
                if (parent == parent.parent_path())
                    throw std::runtime_error("No existing parent");
                parent = parent.parent_path();
            }
            fs::path volume;
#ifdef _WIN32
            std::wstring name(32768, 0);
            if (!GetVolumePathNameW(parent.c_str(), name.data(), static_cast<DWORD>(name.size())))
                throw std::runtime_error("Cannot identify target volume");
            volume = name.c_str();
#else
            struct stat info{};
            if (::stat(parent.c_str(), &info) != 0)
                throw std::runtime_error("Cannot identify target volume");
            volume = std::to_string(info.st_dev);
#endif
            if (!volumes_.contains(volume))
            {
                if (volumes_.size() >= 64)
                    throw std::runtime_error("Too many target volumes");
                volumes_[volume].available_bytes_ = inspectSpace(parent);
            }
            i = parents_.emplace(directory, volume).first;
        }
        volumes_.at(i->second).stage(size, old, reclaim);
    }
    void StoragePlanner::finish(DeltaEstimate& e)
    {
        if (volumes_.size() == 1)
        {
            e.storage_ = volumes_.begin()->second;
            return;
        }
        for (auto& [volume, v] : volumes_)
        {
            e.volumes_.push_back(v);
            auto& total = e.storage_;
            accumulate(total.planned_write_bytes_, v.planned_write_bytes_);
            accumulate(total.minimum_free_bytes_, v.minimum_free_bytes_);
            accumulate(total.conservative_free_bytes_, v.conservative_free_bytes_);
            accumulate(total.replaced_bytes_, v.replaced_bytes_);
            total.largest_staging_bytes_ =
                std::max(total.largest_staging_bytes_, v.largest_staging_bytes_);
        }
    }
    void finishEstimate(PreflightReport& report)
    {
        auto& e = report.delta_.value();
        auto& s = e.storage_;
        e.estimated_payload_bytes_ = e.literal_bytes_;
        accumulate(e.estimated_payload_bytes_, e.full_transfer_bytes_);
        e.estimated_saving_bytes_ = e.reused_file_bytes_;
        accumulate(e.estimated_saving_bytes_, e.reused_block_bytes_);
        e.validate();
        report.logical_ = report.payload_ = e.logical_bytes_;
        report.files_ = e.reused_files_;
        accumulate(report.files_, e.patched_files_);
        accumulate(report.files_, e.full_transfer_files_);
        report.scanned_ = report.files_;
        accumulate(report.scanned_, report.directories_);
        report.source_ = report.destination_ = report.capabilities_ = true;
        report.estimated_write_ = s.planned_write_bytes_;
        report.available_ = s.available_bytes_;
        report.space_ = bool(report.available_);
        auto warn = [&](const char* code)
        { report.issue(IssueOrigin::destination, code, {}, true); };
        auto check = [&](const StorageEstimate& volume)
        {
            if (!volume.available_bytes_)
            {
                report.space_ = false;
                warn("SPACE_UNKNOWN");
            }
            else if (*volume.available_bytes_ < volume.minimum_free_bytes_)
                warn("INSUFFICIENT_SPACE");
            else if (*volume.available_bytes_ < volume.conservative_free_bytes_)
                warn("POSSIBLE_INSUFFICIENT_SPACE");
        };
        if (!e.volumes_.empty())
        {
            report.space_ = true;
            for (auto& v : e.volumes_)
                check(v);
        }
        else
            check(s);
        warn("WRITE_ACCESS_UNVERIFIED");
    }
} // namespace netdisk::service::transfer
