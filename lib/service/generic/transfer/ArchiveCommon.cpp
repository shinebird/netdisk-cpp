#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"

#include <map>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace compression = utils::compression;
    auto archiveNameLess(const std::filesystem::path& left, const std::filesystem::path& right)
        -> bool
    {
#ifdef _WIN32
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
        return left < right;
#endif
    }

    namespace
    {
        auto batchInputs(const std::vector<fs::path>& paths, bool strict, std::stop_token stop)
            -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
        {
            std::vector<compression::ArchiveInput> inputs;
            std::map<fs::path, fs::path, decltype(&archiveNameLess)> names(&archiveNameLess);
            for (const auto& path : paths)
            {
                if (stop.stop_requested())
                    throw core::work::WorkException(core::work::WorkError::cancelled);
                std::error_code error;
                auto source = fs::canonical(path, error);
                if (error == std::errc::no_such_file_or_directory ||
                    error == std::errc::not_a_directory)
                {
                    if (strict)
                        return std::unexpected(ArchiveError::missing);
                    continue;
                }
                if (error == std::errc::permission_denied)
                {
                    return std::unexpected(ArchiveError::denied);
                }
                if (error)
                {
                    throw fs::filesystem_error("Unable to access archive path", path, error);
                }
                if (utils::filesystem::reservedUploadPath(source))
                    return std::unexpected(ArchiveError::denied);
                const auto status = fs::status(source);
                if (!fs::is_regular_file(status) && !fs::is_directory(status))
                {
                    return std::unexpected(ArchiveError::invalid);
                }
                const auto normalized = path.lexically_normal();
                auto name = normalized.has_filename() ? normalized.filename()
                                                      : normalized.parent_path().filename();
                if (name.empty() || name == "." || name == "..")
                {
                    name = source.has_filename() ? source.filename() : fs::path("root");
                }
                const auto [position, inserted] = names.try_emplace(name, source);
                if (inserted)
                {
                    inputs.push_back(
                        {.source_ = std::move(source), .entry_name_ = std::move(name)});
                    continue;
                }
                const auto& previous = position->second;
                if (previous != source &&
                    (archiveNameLess(source, previous) || archiveNameLess(previous, source) ||
                     !fs::equivalent(previous, source)))
                {
                    return std::unexpected(ArchiveError::conflict);
                }
            }
            return inputs;
        }

    } // namespace
    auto legacyArchiveInputs(const std::vector<fs::path>& paths, std::stop_token stop)
        -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
    {
        return batchInputs(paths, false, stop);
    }

    auto selectArchive(const ArchiveRequest& request) -> std::expected<ArchivePlan, ArchiveError>
    {
        if (request.base_path_ && request.paths_.size() > archive_tree_selections)
            return std::unexpected(ArchiveError::too_large);
        if (request.paths_.empty() || (request.base_path_ && (request.base_path_->empty() ||
                                                              request.base_path_->contains('\0'))))
            return std::unexpected(ArchiveError::invalid);
        const bool links = request.links_ != compression::ArchiveLinks::off;
        if (links && (!compression::supportsLinks(request.method_) || !request.codec_.empty()))
            return std::unexpected(ArchiveError::invalid);
        const auto* profile = compression::findProfile(
            request.method_.empty() ? std::string_view("zip") : std::string_view(request.method_),
            request.codec_);
        if (!profile)
            return std::unexpected(ArchiveError::invalid);
        const auto level = request.level_.value_or(profile->default_level_);
        if (level < profile->min_level_ || level > profile->max_level_)
            return std::unexpected(ArchiveError::invalid);
        return ArchivePlan{{}, profile, level, links};
    }

    auto prepareArchive(const ArchiveRequest& request, std::stop_token stop, bool diagnostics,
                        const utils::compression::ArchivePlanningObserver& observer)
        -> std::expected<ArchivePlan, ArchiveError>
    {
        auto plan = selectArchive(request);
        if (!plan)
            return plan;
        try
        {
            if (plan->links_)
            {
                auto inputs = linkedInputs(request, stop, observer);
                if (!inputs)
                    return std::unexpected(inputs.error());
                plan->inputs_ = std::move(*inputs);
                return plan;
            }
            if (request.base_path_)
            {
                auto inputs = treeInputs(request, stop);
                if (!inputs)
                    return std::unexpected(inputs.error());
                plan->inputs_ = std::move(*inputs);
                return plan;
            }
            std::vector<fs::path> paths;
            paths.reserve(request.paths_.size());
            for (const auto& value : request.paths_)
            {
                const auto& path = paths.emplace_back(localPath(value));
                if (!path.is_absolute())
                    return std::unexpected(ArchiveError::invalid);
            }
            auto inputs = batchInputs(paths, true, stop);
            if (!inputs)
                return std::unexpected(inputs.error());
            plan->inputs_ = std::move(*inputs);
            return plan;
        }
        catch (const compression::LinkError&)
        {
            if (diagnostics)
                throw;
            return std::unexpected(ArchiveError::invalid);
        }
        catch (const std::invalid_argument&)
        {
            return std::unexpected(ArchiveError::invalid);
        }
        catch (const std::system_error& e)
        {
            auto ec = e.code();
            if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory)
                return std::unexpected(ArchiveError::missing);
            if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
                return std::unexpected(ArchiveError::denied);
            if (ec == std::errc::invalid_argument || ec == std::errc::illegal_byte_sequence ||
                ec == std::errc::filename_too_long)
                return std::unexpected(ArchiveError::invalid);
            return std::unexpected(ArchiveError::failed);
        }
    }

} // namespace netdisk::service::transfer
