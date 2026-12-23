#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace compression = utils::compression;

    namespace
    {
        auto componentLess(const fs::path& a, const fs::path& b) -> bool
        {
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
                                                archiveNameLess);
        }

        auto afterPrefix(const fs::path& path, const fs::path& prefix)
            -> std::optional<fs::path::iterator>
        {
            auto it = path.begin();
            for (const auto& part : prefix)
            {
                if (it == path.end() || archiveNameLess(*it, part) || archiveNameLess(part, *it))
                    return {};
                ++it;
            }
            return it;
        }

        auto cleanPath(const fs::path& path) -> fs::path
        {
            if (!path.is_absolute())
                throw std::invalid_argument("Expected an absolute archive path");
            // Windows search results use '/' even when the selected base uses '\'.
            auto result = path.root_path();
            result.make_preferred();
            for (const auto& part : path.relative_path())
            {
                if (part.empty() || part == ".")
                    continue;
                if (!utils::filesystem::validUploadFileName(part) ||
                    part.native().find_first_of(fs::path("\\:").native()) !=
                        fs::path::string_type::npos)
                    throw std::invalid_argument("Invalid archive path component");
                result /= part;
            }
            return result;
        }
    } // namespace

    auto linkedInputs(const ArchiveRequest& request, std::stop_token stop,
                      const utils::compression::ArchivePlanningObserver& observer)
        -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
    {
        if (request.paths_.size() > archive_tree_selections)
            return std::unexpected(ArchiveError::too_large);
        std::optional<fs::path> base;
        if (request.base_path_)
        {
            base = cleanPath(files::absolutePath(*request.base_path_));
            checkBatchPath(*base);
            if (!fs::is_directory(*base))
                return std::unexpected(ArchiveError::invalid);
        }
        std::vector<compression::ArchiveInput> roots;
        std::set<fs::path, decltype(&componentLess)> sources(&componentLess), names(&componentLess);
        for (const auto& value : request.paths_)
        {
            if (stop.stop_requested())
                throw core::work::WorkException(core::work::WorkError::cancelled);
            const auto path = cleanPath(localPath(value));
            if (!path.has_filename() || (compression::existingArchiveRoot() &&
                                         afterPrefix(path, *compression::existingArchiveRoot())))
                return std::unexpected(ArchiveError::denied);
            checkBatchPath(path.parent_path());
            auto name = path.filename();
            if (base)
            {
                const auto tail = afterPrefix(path, *base);
                if (!tail || *tail == path.end())
                    return std::unexpected(ArchiveError::denied);
                name.clear();
                for (auto it = *tail; it != path.end(); ++it)
                    name /= *it;
            }
            const auto [pos, added] = sources.emplace(path);
            if (!added)
                continue;
            if ((pos != sources.begin() && afterPrefix(path, *std::prev(pos))) ||
                (std::next(pos) != sources.end() && afterPrefix(*std::next(pos), path)) ||
                !names.insert(name).second)
                return std::unexpected(ArchiveError::conflict);
            roots.push_back({path, name,
                             base ? compression::ArchiveLayout::relative
                                  : compression::ArchiveLayout::top_level});
        }
        try
        {
            return compression::planLinkedArchive(roots, stop, observer);
        }
        catch (const compression::ArchiveLimit&)
        {
            return std::unexpected(ArchiveError::too_large);
        }
    }

    auto treeInputs(const ArchiveRequest& request, std::stop_token stop)
        -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
    {
        const auto base = cleanPath(files::absolutePath(request.base_path_.value()));
        checkBatchPath(base);
        const auto root = fs::canonical(base);
        if (!fs::is_directory(root))
            return std::unexpected(ArchiveError::invalid);
        const auto* temporary = compression::existingArchiveRoot();
        if (temporary && afterPrefix(root, *temporary))
            return std::unexpected(ArchiveError::denied);

        std::vector<compression::ArchiveInput> inputs;
        std::set<std::string_view> selections;
        std::map<fs::path, std::size_t, decltype(&componentLess)> names(&componentLess);
        for (const auto& text : request.paths_)
        {
            if (stop.stop_requested())
                throw core::work::WorkException(core::work::WorkError::cancelled);
            if (!selections.emplace(text).second)
                continue;
            const auto path = cleanPath(localPath(text));
            const auto tail = afterPrefix(path, base);
            if (!tail)
                return std::unexpected(ArchiveError::denied);
            if (*tail == path.end())
                return std::unexpected(ArchiveError::invalid);
            checkBatchPath(path);
            auto source = fs::canonical(path);
            const auto first = afterPrefix(source, root);
            if (!first || *first == source.end() || (temporary && afterPrefix(source, *temporary)))
                return std::unexpected(ArchiveError::denied);
            fs::path parent;
            for (auto it = source.begin(); it != *first; ++it)
                parent /= *it;
            if (!fs::equivalent(parent, root))
                return std::unexpected(ArchiveError::denied);
            fs::path name;
            for (auto it = *first; it != source.end(); ++it)
                name /= *it;
            const auto [pos, inserted] = names.try_emplace(name, inputs.size());
            if (!inserted)
            {
                if (!fs::equivalent(inputs[pos->second].source_, source))
                    return std::unexpected(ArchiveError::conflict);
                continue;
            }
            // Component ordering keeps a directory and all its descendants contiguous.
            if ((pos != names.begin() && afterPrefix(name, std::prev(pos)->first)) ||
                (std::next(pos) != names.end() && afterPrefix(std::next(pos)->first, name)))
                return std::unexpected(ArchiveError::conflict);
            auto version = compression::archiveSourceVersion(source);
            inputs.push_back({std::move(source), std::move(name),
                              compression::ArchiveLayout::relative, std::move(version)});
        }
        return inputs;
    }
} // namespace netdisk::service::transfer
