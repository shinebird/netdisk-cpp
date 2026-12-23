#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/filesystem/FileLinks.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <iterator>
#include <limits>
#include <stdexcept>

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace archive = utils::compression;
    namespace disk = utils::filesystem;
    namespace
    {
        void check(std::stop_token stop)
        {
            if (stop.stop_requested())
                throw core::work::WorkException(core::work::WorkError::cancelled);
        }
        void add(std::uint64_t& n, std::uint64_t amount)
        {
            if (amount > std::numeric_limits<std::uint64_t>::max() - n)
                throw archive::ArchiveLimit("Size overflow");
            n += amount;
        }
        auto nameOf(const fs::path& path) -> std::string
        {
            auto u = path.generic_u8string();
            return {u.begin(), u.end()};
        }
        auto clean(const fs::path& path) -> bool
        {
            if (path.empty() || path.has_root_path())
                return false;
            for (const auto& part : path)
                if (!disk::validUploadFileName(part) || disk::protectedEntryName(part) ||
                    part.native().find_first_of(fs::path("\\:").native()) !=
                        fs::path::string_type::npos)
                    return false;
            return true;
        }
    } // namespace
    PreflightPermit::PreflightPermit(PreflightBudget& budget, std::optional<std::int64_t> owner)
        : budget_(budget), owner_(owner)
    {
        std::lock_guard lock(budget.mutex_);
        if (owner ? (budget.owners_.size() >= 4 || !budget.owners_.insert(*owner).second)
                  : budget.destinations_ >= 8)
            throw core::work::WorkException(core::work::WorkError::busy);
        if (!owner)
            ++budget.destinations_;
    }
    PreflightPermit::~PreflightPermit()
    {
        std::lock_guard lock(budget_.mutex_);
        if (owner_)
            budget_.owners_.erase(*owner_);
        else
            --budget_.destinations_;
    }
    auto unavailablePreflight(std::string code) -> PreflightReport
    {
        PreflightReport report;
        report.incomplete_ = true;
        report.issue(IssueOrigin::transfer, std::move(code), {}, true);
        return report;
    }
    auto linkMode(utils::compression::ArchiveLinks mode) -> std::string
    {
        using enum utils::compression::ArchiveLinks;
        return mode == off ? "off" : mode == strict ? "error" : "copy";
    }
    auto linkMode(std::string_view name) -> utils::compression::ArchiveLinks
    {
        using enum utils::compression::ArchiveLinks;
        if (name == "off")
            return off;
        if (name == "error")
            return strict;
        if (name == "copy")
            return copy;
        throw std::invalid_argument("Invalid link mode");
    }
    auto PreflightReport::status() const -> std::string_view
    {
        if (errors_)
            return "BLOCKED";
        if (incomplete_)
            return "INCOMPLETE";
        return warnings_ ? "WARNING" : "READY";
    }
    void PreflightReport::finish(bool copy)
    {
        if (estimated_skipped_ && source_ && destination_ && !incomplete_)
        {
            if (!estimated_skipped_->valid(files_, payload_))
                throw std::invalid_argument("Invalid skip estimate");
            estimated_write_ = payload_ - estimated_skipped_->bytes_;
        }
        if (content_)
        {
            auto& x = *content_;
            x.complete_ =
                x.complete_ && source_ && destination_ && !incomplete_ && !x.unresolved_.files_;
            if (x.complete_ && !errors_)
                estimated_write_ = payload_ - x.identical_.bytes_;
            if (!x.complete_ && !errors_)
                issue(IssueOrigin::transfer, "CONTENT_CHECK_INCOMPLETE");
            validateEstimate();
        }
        else if (comparison_ && source_ && destination_ && !incomplete_ && !errors_)
        {
            const auto& c = *comparison_;
            if (c.candidates_ > files_ || c.replaced_ > files_ - c.candidates_ ||
                c.bytes_ > payload_)
                throw std::invalid_argument("Invalid comparison counts");
            created_files_ = files_ - c.candidates_ - c.replaced_;
            if (c.policy_ == utils::compression::ArchiveConflictPolicy::overwrite_if_different)
            {
                minimum_write_ = payload_ - c.bytes_;
                maximum_write_ = payload_;
            }
            else
                matched_write_ = payload_ - c.bytes_;
            validateEstimate();
        }
        if (!available_)
            return;
        if (comparison_ && !created_files_ && !estimated_write_)
            return;
        if (estimated_write_.value_or(minimum_write_.value_or(matched_write_.value_or(payload_))) >
            *available_)
            issue(IssueOrigin::destination, "INSUFFICIENT_SPACE", {}, true);
        else if (maximum_write_ && *maximum_write_ > *available_)
            issue(IssueOrigin::destination, "POSSIBLE_INSUFFICIENT_SPACE", {}, true);
        else if (copy && fallback_ > *available_ - payload_)
            issue(IssueOrigin::destination, "FALLBACK_SPACE", {}, true);
    }

    void PreflightScan::prepare(std::stop_token stop)
    {
        if (selection_.paths_.size() > archive_tree_selections)
            throw archive::ArchiveLimit("Too many paths");
        if (!selectArchive(selection_))
        {
            report_.issue(IssueOrigin::source, "UNSUPPORTED_PROFILE");
            return;
        }
        report_.capabilities_ = true;
        std::set<fs::path, decltype(&archiveNameLess)> paths(&archiveNameLess);
        for (auto& value : selection_.paths_)
        {
            check(stop);
            const auto path = localPath(value).lexically_normal();
            if (!path.is_absolute())
            {
                report_.issue(IssueOrigin::source, "INVALID_SOURCE");
                continue;
            }
            if (!paths.insert(path).second)
                report_.issue(IssueOrigin::source, "DUPLICATE_SELECTION", nameOf(path.filename()),
                              true);
        }
        for (const auto& path : paths)
        {
            check(stop);
            for (auto parent = path.parent_path(); parent != path;)
            {
                if (paths.contains(parent))
                {
                    report_.issue(IssueOrigin::source, "OVERLAPPING_SELECTION",
                                  nameOf(path.filename()));
                    break;
                }
                if (parent == parent.root_path())
                    break;
                parent = parent.parent_path();
            }
        }
        if (report_.errors_)
            return;
        auto plan = prepareArchive(selection_, stop, true,
                                   [this](bool resolving, std::size_t count)
                                   {
                                       if (progress_)
                                           progress_->planning(resolving, count);
                                   });
        check(stop);
        if (!plan)
        {
            switch (plan.error())
            {
            case ArchiveError::conflict:
                report_.issue(IssueOrigin::source, "DUPLICATE_ARCHIVE_NAME");
                break;
            case ArchiveError::missing:
                report_.issue(IssueOrigin::source, "SOURCE_MISSING");
                break;
            case ArchiveError::denied:
                report_.issue(IssueOrigin::source, "SOURCE_DENIED");
                break;
            case ArchiveError::too_large:
                throw archive::ArchiveLimit("Plan too large");
            default:
                report_.issue(IssueOrigin::source, selection_.links_ != archive::ArchiveLinks::off
                                                       ? "UNSUPPORTED_LINK"
                                                   : selection_.base_path_ ? "INVALID_BASE_PATH"
                                                                           : "INVALID_SOURCE");
            }
            return;
        }
        plan_ = std::move(*plan);
        cursor_.emplace(plan_->inputs_);
    }
    auto PreflightScan::inspect(const archive::ArchiveInput& input) -> std::optional<ManifestEntry>
    {
        using enum archive::ArchiveMember;
        auto& r = report_;
        if (input.entry_name_.empty())
        {
            ++r.skipped_;
            return {};
        }
        ManifestEntry e{nameOf(input.entry_name_), {}, nameOf(input.target_)};
        if (!clean(input.entry_name_))
        {
            r.issue(IssueOrigin::source, "INVALID_ENTRY", e.name_);
            return {};
        }
        auto kind = input.member_;
        if (kind == original)
        {
            auto st = fs::symlink_status(input.source_);
            if (fs::is_directory(st))
                kind = directory;
            else if (fs::is_regular_file(st))
                kind = regular;
            else
            {
                if (input.layout_ == archive::ArchiveLayout::relative)
                    r.issue(IssueOrigin::source, "UNSUPPORTED_ENTRY", e.name_);
                else
                    ++r.skipped_;
                return {};
            }
        }
        if (kind == directory)
        {
            e.kind_ = "DIRECTORY";
            if (incremental_)
                e.local_ = ContentFile{input.source_, archive::archiveSourceVersion(input.source_)};
            ++r.directories_;
        }
        else if (kind == symbolic || kind == hard)
        {
            e.size_ = input.linked_size_;
            add(r.fallback_, e.size_);
            if (kind == symbolic)
            {
                e.kind_ = "SYMBOLIC_LINK";
                ++r.symbolic_;
            }
            else
            {
                e.kind_ = "HARD_LINK";
                ++r.hard_;
                add(r.logical_, e.size_);
                add(r.saved_, e.size_);
                add(r.potential_, e.size_);
            }
        }
        else
        {
            auto file = archive::inspectArchiveFile(input);
            e.kind_ = "REGULAR";
            e.size_ = file.size_;
            if (content_ && (e.size_ || incremental_))
                e.local_ =
                    ContentFile{input.source_, archive::contentVersion(input.source_, e.size_)};
            ++r.files_;
            add(r.logical_, e.size_);
            add(r.payload_, e.size_);
            if (!plan_->links_ && file.multiple_)
            {
                if (file.identity_.empty())
                    r.potential_known_ = false;
                else if (!ids_.insert(file.identity_).second)
                    add(r.potential_, e.size_);
                else if ((budget_ += 128 + file.identity_.size()) > 256UZ * 1024 * 1024)
                    throw archive::ArchiveLimit("Identity budget");
            }
        }
        return e;
    }
    auto PreflightScan::next(std::stop_token stop) -> PreflightBatch
    {
        PreflightBatch batch;
        std::size_t bytes = 512;
        auto& r = report_;
        try
        {
            check(stop);
            if (!cursor_ && !done_)
                prepare(stop);
            if (!cursor_)
                done_ = true;
            for (unsigned n = 0; !done_ && n < 512 && batch.entries_.size() < manifest_batch; ++n)
            {
                check(stop);
                if (!pending_)
                {
                    auto entry = cursor_->next();
                    if (!entry)
                    {
                        r.source_ = !r.errors_;
                        done_ = true;
                        break;
                    }
                    if (r.scanned_ == 1000000)
                        throw archive::ArchiveLimit("Entries");
                    ++r.scanned_;
                    if (progress_ && r.scanned_ % 128 == 0)
                        progress_->scan(r);
                    try
                    {
                        pending_ = inspect(*entry);
                    }
                    catch (const std::system_error&)
                    {
                        r.issue(IssueOrigin::source, "SOURCE_UNREADABLE",
                                nameOf(entry->entry_name_));
                    }
                    if (!pending_)
                        continue;
                }
                auto cost = 128 + 6 * (pending_->name_.size() + pending_->target_.size());
                if (bytes + cost > manifest_bytes)
                {
                    if (batch.entries_.empty())
                        throw archive::ArchiveLimit("Manifest entry");
                    break;
                }
                bytes += cost;
                batch.entries_.push_back(std::move(*pending_));
                pending_.reset();
            }
        }
        catch (const archive::ArchiveLimit&)
        {
            r.incomplete_ = true;
            r.issue(IssueOrigin::source, "INSPECTION_LIMIT", {}, true);
            done_ = true;
        }
        catch (const archive::LinkError& e)
        {
            r.issue(IssueOrigin::source, e.what(), nameOf(e.entry_));
            done_ = true;
        }
        catch (const core::work::WorkException&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            check(stop);
            r.issue(IssueOrigin::source, "SOURCE_UNREADABLE");
            done_ = true;
        }
        check(stop);
        batch.scanned_ = r.scanned_;
        if (progress_)
            progress_->scan(r);
        if (done_ && batch.entries_.empty())
        {
            if (r.skipped_)
                r.issue(IssueOrigin::source, "SKIPPED_ENTRIES", {}, true);
            if (!r.source_)
                r.incomplete_ = true;
            batch.summary_ = std::move(r);
        }
        return batch;
    }

    auto inspectDestination(const DestinationCheck& request, const Manifest& entries, bool restore,
                            std::stop_token stop, Manifest* targets, bool incremental)
        -> PreflightReport
    {
        using Kind = disk::EntryKind;
        PreflightReport report;
        if (!utils::compression::validConflictPolicy(request.conflict_, request.links_) ||
            (request.save_ && skipsExisting(request.conflict_)))
            throw std::invalid_argument("Invalid skip policy");
        if (request.conflict_ == utils::compression::ArchiveConflictPolicy::skip)
            report.estimated_skipped_.emplace();
        if (comparesExisting(request.conflict_))
            report.comparison_.emplace().policy_ = request.conflict_;
        if (entries.size() > manifest_batch)
            throw std::invalid_argument("Manifest too large");
        if (request.mode_ == PreflightMode::content)
        {
            if (!targets || !report.comparison_ || request.save_ ||
                request.links_ != archive::ArchiveLinks::off)
                throw std::invalid_argument("Invalid comparison request");
            auto& content = report.content_.emplace();
            content.complete_ = false;
            *targets = entries;
            for (auto& entry : *targets)
            {
                entry.local_.reset();
                if (incremental)
                    entry.action_ = entry.kind_ == "DIRECTORY" ? 'D' : 'C';
                if (entry.kind_ == "REGULAR")
                {
                    ++content.unresolved_.files_;
                    add(content.unresolved_.bytes_, entry.size_);
                }
            }
        }
        const auto directory = localPath(request.directory_);
        if (request.directory_.contains('\0') || !directory.is_absolute())
            throw std::invalid_argument("Absolute destination required");
        if (!request.save_ &&
            !selectArchive(ArchiveRequest{
                {"entry"}, request.method_, request.codec_, request.level_, {}, request.links_}))
            report.issue(IssueOrigin::destination, "UNSUPPORTED_PROFILE");
        if (!request.save_ && request.links_ != archive::ArchiveLinks::off && !restore)
            report.issue(IssueOrigin::destination, "UNSUPPORTED_LINK_RESTORE");
        report.capabilities_ = true;
        auto probe = [](const fs::path& p,
                        std::optional<std::uint64_t>* size = nullptr) -> std::optional<Kind>
        {
            try
            {
                const auto entry = disk::inspectEntry(p);
                if (size)
                    *size = entry.size_;
                return entry.links_.kind_;
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::no_such_file_or_directory)
                    return {};
                throw;
            }
        };
        bool missing = false;
        try
        {
            auto parent = directory.root_path();
            if (probe(parent) != Kind::directory)
            {
                report.issue(IssueOrigin::destination, "DESTINATION_UNAVAILABLE");
                return report;
            }
            for (const auto& part : directory.relative_path())
            {
                check(stop);
                if (part.empty() || part == ".")
                    continue;
                if (!clean(part))
                    throw std::invalid_argument("Invalid destination");
                if (missing)
                    continue;
                const auto type = probe(parent / part);
                if (!type)
                {
                    missing = true;
                    continue;
                }
                if (type != Kind::directory)
                {
                    report.issue({"ERROR",
                                  "DESTINATION_TYPE_CONFLICT",
                                  {},
                                  IssueOrigin::destination,
                                  Kind::directory,
                                  *type});
                    return report;
                }
                parent /= part;
            }
            std::error_code ec;
            const auto space = fs::space(parent, ec);
            if (!ec && space.available != static_cast<std::uintmax_t>(-1))
            {
                report.available_ = space.available;
                report.space_ = true;
            }
            else
                report.issue(IssueOrigin::destination, "SPACE_UNKNOWN", {}, true);
        }
        catch (const std::system_error&)
        {
            report.issue(IssueOrigin::destination, "DESTINATION_UNAVAILABLE");
            return report;
        }
        if (entries.empty())
        {
            report.issue(IssueOrigin::destination, "WRITE_ACCESS_UNVERIFIED", {}, true);
            if (!request.save_ && request.links_ != archive::ArchiveLinks::off)
                report.issue(IssueOrigin::destination, "LINK_CREATION_UNVERIFIED", {}, true);
            if (request.method_ == "7z")
                report.issue(IssueOrigin::destination, "TEMPORARY_SPACE_UNKNOWN", {}, true);
        }
        for (const auto& e : entries)
        {
            check(stop);
            const auto name = localPath(e.name_);
            const bool symbolic = e.kind_ == "SYMBOLIC_LINK";
            const bool link = symbolic || e.kind_ == "HARD_LINK";
            if (e.name_.contains('\0') || e.target_.contains('\0') || !clean(name) ||
                e.name_.contains('\\') || (link && request.links_ == archive::ArchiveLinks::off) ||
                (!link && (e.kind_ != "DIRECTORY" && e.kind_ != "REGULAR")) ||
                (!link && !e.target_.empty()))
                throw std::invalid_argument("Invalid manifest");
            if (link)
            {
                const auto target = localPath(e.target_);
                const auto resolved =
                    symbolic ? (name.parent_path() / target).lexically_normal() : target;
                if (target.empty() || target.has_root_path() || e.target_.contains('\\') ||
                    !clean(resolved))
                    throw std::invalid_argument("Invalid link target");
            }
            auto resolve = [&](archive::ArchiveCounts ContentEstimate::* field)
            {
                if (!report.content_ || e.kind_ != "REGULAR")
                    return;
                auto& x = *report.content_;
                --x.unresolved_.files_;
                x.unresolved_.bytes_ -= e.size_;
                auto& bucket = x.*field;
                ++bucket.files_;
                add(bucket.bytes_, e.size_);
            };
            if (missing)
            {
                resolve(&ContentEstimate::created_);
                continue;
            }
            auto current = directory;
            try
            {
                std::uint32_t segment{};
                for (auto it = name.begin(); it != name.end(); ++it, ++segment)
                {
                    check(stop);
                    current /= *it;
                    std::optional<std::uint64_t> size;
                    const auto kind = probe(current, &size);
                    if (!kind)
                    {
                        resolve(&ContentEstimate::created_);
                        break;
                    }
                    if (std::next(it) != name.end() || e.kind_ == "DIRECTORY")
                    {
                        if (*kind == Kind::directory)
                            continue;
                        report.issue({"ERROR", "DESTINATION_TYPE_CONFLICT", e.name_,
                                      IssueOrigin::destination, Kind::directory, *kind, segment});
                        break;
                    }
                    const auto expected = symbolic ? Kind::symbolic_link : Kind::regular;
                    const bool replaceable = *kind == Kind::regular;
                    if (replaceable && report.comparison_)
                    {
                        auto& estimate = *report.comparison_;
                        const bool different = size && *size != e.size_;
                        if (incremental && size)
                        {
                            auto& out = targets->at(&e - entries.data());
                            out.action_ = different ? 'R' : e.size_ ? '?' : 'S';
                            out.existing_size_ = *size;
                            out.local_ =
                                ContentFile{current, archive::contentVersion(current, *size)};
                        }
                        if (different)
                        {
                            ++estimate.replaced_;
                            resolve(&ContentEstimate::different_);
                        }
                        else if (report.content_)
                        {
                            if (!size)
                                report.issue(IssueOrigin::destination, "DESTINATION_COMPARE_FAILED",
                                             e.name_);
                            else if (!e.size_)
                                resolve(&ContentEstimate::identical_);
                            else
                            {
                                auto index = static_cast<std::uint32_t>(&e - entries.data());
                                if (!incremental)
                                    targets->at(index).local_ = ContentFile{
                                        current, archive::contentVersion(current, e.size_)};
                                report.candidates_.push_back(index);
                                ++estimate.candidates_;
                                add(estimate.bytes_, e.size_);
                            }
                            break;
                        }
                        else
                        {
                            ++estimate.candidates_;
                            add(estimate.bytes_, e.size_);
                        }
                        report.issue(
                            {different &&
                                     request.conflict_ ==
                                         utils::compression::ArchiveConflictPolicy::skip_identical
                                 ? "ERROR"
                                 : "WARNING",
                             different ? "DESTINATION_SIZE_MISMATCH"
                             : size    ? "DESTINATION_COMPARE_REQUIRED"
                                       : "DESTINATION_SIZE_UNKNOWN",
                             e.name_, IssueOrigin::destination, expected, *kind, segment});
                        break;
                    }
                    const bool skip =
                        replaceable &&
                        request.conflict_ == utils::compression::ArchiveConflictPolicy::skip;
                    if (skip)
                    {
                        ++report.estimated_skipped_->files_;
                        add(report.estimated_skipped_->bytes_, e.size_);
                    }
                    report.issue(
                        {replaceable && request.conflict_ !=
                                            utils::compression::ArchiveConflictPolicy::error
                             ? "WARNING"
                             : "ERROR",
                         skip          ? "DESTINATION_WILL_SKIP"
                         : replaceable ? "DESTINATION_EXISTS"
                                       : "DESTINATION_TYPE_CONFLICT",
                         e.name_, IssueOrigin::destination, expected, *kind, segment});
                }
            }
            catch (const archive::ContentChanged&)
            {
                report.issue(IssueOrigin::destination, "DESTINATION_CHANGED", e.name_);
            }
            catch (const std::system_error&)
            {
                report.issue(IssueOrigin::destination, "DESTINATION_UNAVAILABLE", e.name_);
            }
        }
        if (report.content_)
            report.content_->complete_ = !report.content_->unresolved_.files_;
        report.destination_ = true;
        return report;
    }
} // namespace netdisk::service::transfer
