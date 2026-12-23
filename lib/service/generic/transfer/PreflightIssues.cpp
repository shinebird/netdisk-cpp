#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace netdisk::service::transfer
{
    namespace
    {
        constexpr std::array<std::string_view, 4> origins{"SOURCE", "DESTINATION", "TRANSFER",
                                                          "UNKNOWN"};
        void add(std::uint64_t& value, std::uint64_t increment)
        {
            if (increment > std::numeric_limits<std::uint64_t>::max() - value)
                throw std::overflow_error("Preflight count overflow");
            value += increment;
        }
        auto displayable(std::string_view path) -> bool
        {
            if (path.empty())
                return true;
            if (path.size() > issue_path_limit || path.front() == '/' || path.contains('\\') ||
                path.contains(':') || path.contains('\0'))
                return false;
            for (;;)
            {
                const auto sep = path.find('/');
                const auto part = path.substr(0, sep);
                if (part.empty() || part == "." || part == "..")
                    return false;
                if (sep == path.npos)
                    return true;
                path.remove_prefix(sep + 1);
            }
        }
        auto validKey(std::string_view severity, std::string_view code) -> bool
        {
            return (severity == "ERROR" || severity == "WARNING") && !code.empty() &&
                   code.size() <= 64 &&
                   code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == code.npos;
        }
        // Capability and root checks can occur in every destination batch.
        auto rootIssue(const PreflightIssue& i) -> bool
        {
            return i.origin_ == IssueOrigin::destination && i.entry_.empty() && !i.entry_omitted_ &&
                   (i.code_ == "UNSUPPORTED_PROFILE" || i.code_ == "UNSUPPORTED_LINK_RESTORE" ||
                    i.code_ == "SPACE_UNKNOWN" || i.code_ == "DESTINATION_TYPE_CONFLICT" ||
                    i.code_ == "DESTINATION_UNAVAILABLE");
        }
    } // namespace
    auto issueOriginName(IssueOrigin origin) -> std::string_view
    {
        return origins.at(std::to_underlying(origin));
    }
    auto parseIssueOrigin(std::string_view name) -> IssueOrigin
    {
        const auto it = std::ranges::find(origins, name);
        if (it == origins.end())
            throw std::invalid_argument("Invalid issue origin");
        return static_cast<IssueOrigin>(it - origins.begin());
    }
    auto PreflightReport::omittedIssues() const -> std::uint64_t
    {
        auto total = errors_;
        add(total, warnings_);
        if (issues_.size() > total)
            throw std::invalid_argument("Invalid issue count");
        return total - issues_.size();
    }
    auto PreflightReport::groupFor(IssueOrigin origin, const std::string& severity,
                                   const std::string& code) -> PreflightIssueGroup*
    {
        for (auto& group : groups_)
            if (group.key() == std::tie(origin, severity, code))
                return &group;
        if (groups_.size() >= issue_group_limit)
        {
            groups_complete_ = false;
            truncated_ = true;
            if (severity != "ERROR")
                return nullptr;
            // A new blocking category can displace a warning, never another error.
            auto last = std::find_if(groups_.rbegin(), groups_.rend(),
                                     [](const auto& g) { return g.severity_ == "WARNING"; });
            if (last == groups_.rend())
                return nullptr;
            std::erase_if(issues_, [&](const auto& i) { return i.key() == last->key(); });
            *last = {origin, severity, code};
            return &*last;
        }
        return &groups_.emplace_back(origin, severity, code);
    }

    void PreflightReport::retain(const PreflightIssue& item, PreflightIssueGroup& group)
    {
        if (issues_.size() == issue_limit)
        {
            truncated_ = true;
            // Reserve one example per category. For extra slots prefer errors,
            // then balance categories of equal severity, keeping earlier samples.
            PreflightIssueGroup* donor = nullptr;
            for (auto& other : groups_)
            {
                if (other.retained_ <= 1 || &other == &group)
                    continue;
                if (group.retained_ && other.severity_ == group.severity_ &&
                    other.retained_ <= group.retained_ + 1)
                    continue;
                if (group.retained_ && group.severity_ == "WARNING" && other.severity_ == "ERROR")
                    continue;
                if (!donor || (donor->severity_ == "ERROR" && other.severity_ == "WARNING") ||
                    (donor->severity_ == other.severity_ && other.retained_ > donor->retained_))
                    donor = &other;
            }
            if (!donor)
                return;
            const auto it = std::find_if(issues_.rbegin(), issues_.rend(),
                                         [&](const auto& i) { return i.key() == donor->key(); });
            issues_.erase(std::prev(it.base()));
            --donor->retained_;
        }
        issues_.push_back(item);
        ++group.retained_;
    }
    void PreflightReport::issue(IssueOrigin origin, std::string code, std::string entry,
                                bool warning)
    {
        issue({warning ? "WARNING" : "ERROR", std::move(code), std::move(entry), origin});
    }
    void PreflightReport::issue(PreflightIssue item)
    {
        add(item.severity_ == "WARNING" ? warnings_ : errors_, 1);
        if (!displayable(item.entry_))
        {
            item.entry_.clear();
            item.entry_omitted_ = true;
            item.conflict_segment_.reset();
        }
        if (item.entry_omitted_)
        {
            truncated_ = true;
            add(omitted_paths_, 1);
        }
        if (auto* group = groupFor(item.origin_, item.severity_, item.code_))
        {
            add(group->count_, 1);
            retain(item, *group);
        }
    }

    void PreflightReport::validateContent(std::uint64_t files, std::uint64_t bytes) const
    {
        if (!content_ || !comparison_ || !comparesExisting(comparison_->policy_))
            throw std::invalid_argument("Missing content comparison");
        const auto& x = *content_;
        const auto& c = *comparison_;
        if (files > 1000000 || c.candidates_ > files || c.replaced_ > files - c.candidates_ ||
            c.bytes_ > bytes || c.bytes_ < c.candidates_ || (!c.candidates_ && c.bytes_) ||
            x.source_read_ > c.bytes_ || x.destination_read_ > x.source_read_ ||
            c.replaced_ > x.different_.files_ || x.identical_.bytes_ > x.destination_read_ ||
            x.created_.files_ > files - c.candidates_ - c.replaced_ ||
            x.created_.bytes_ > bytes - c.bytes_ ||
            (x.complete_ &&
             (x.different_.files_ - c.replaced_ > c.candidates_ ||
              (x.different_.files_ == c.replaced_ && x.identical_.bytes_ != c.bytes_))) ||
            (x.complete_ && (x.unresolved_.files_ || x.source_read_ != c.bytes_ ||
                             x.destination_read_ != c.bytes_)) ||
            (x.different_.files_ && !errors_ &&
             c.policy_ == utils::compression::ArchiveConflictPolicy::skip_identical))
            throw std::invalid_argument("Invalid content comparison");
        for (auto b : {x.created_, x.identical_, x.different_, x.unresolved_})
        {
            if (!b.fits(files, bytes))
                throw std::invalid_argument("Invalid content totals");
            files -= b.files_;
            bytes -= b.bytes_;
        }
        if (files || bytes)
            throw std::invalid_argument("Incomplete content totals");
    }
    void PreflightReport::validateEstimate() const
    {
        const bool estimates = minimum_write_ || maximum_write_ || matched_write_ || created_files_;

        if (delta_)
        {
            delta_->validate();
            const auto& d = *delta_;
            if (!source_ || !destination_ || incomplete_ || errors_ || content_ || estimates ||
                estimated_skipped_ || comparison_ || logical_ != d.logical_bytes_ ||
                payload_ != logical_ || available_ != d.storage_.available_bytes_ ||
                estimated_write_ != d.storage_.planned_write_bytes_ || files_ < d.reused_files_ ||
                files_ - d.reused_files_ < d.patched_files_ ||
                files_ - d.reused_files_ - d.patched_files_ != d.full_transfer_files_)
                throw std::invalid_argument("Unexpected delta estimate");
            return;
        }
        if (content_)
        {
            if (!comparison_ || estimated_skipped_ || estimates ||
                (source_ && (!batch_token_.empty() || !candidates_.empty() ||
                             (content_->complete_ && (!destination_ || incomplete_)))) ||
                (!content_->complete_ && source_ && !errors_) ||
                (estimated_write_.has_value() !=
                 (source_ && destination_ && !incomplete_ && !errors_ && content_->complete_)) ||
                (estimated_write_ && *estimated_write_ != payload_ - content_->identical_.bytes_))
                throw std::invalid_argument("Invalid content estimate");
            if (source_ && destination_)
                validateContent(files_, payload_);
            return;
        }
        if (estimates &&
            (!comparison_ || !source_ || !destination_ || incomplete_ || !created_files_))
            throw std::invalid_argument("Unexpected comparison estimate");
        if (comparison_)
        {
            const auto& c = *comparison_;
            const bool overwrite =
                c.policy_ == utils::compression::ArchiveConflictPolicy::overwrite_if_different;
            if (estimated_skipped_ || !comparesExisting(c.policy_) || c.candidates_ > 1000000 ||
                c.replaced_ > 1000000 - c.candidates_ || (!c.candidates_ && c.bytes_))
                throw std::invalid_argument("Invalid comparison counts");
            if (source_ && destination_ && !incomplete_ && !errors_ && !estimates)
                throw std::invalid_argument("Missing comparison estimate");
            if (estimates &&
                (c.bytes_ > payload_ || c.candidates_ + c.replaced_ > files_ ||
                 *created_files_ != files_ - c.candidates_ - c.replaced_ ||
                 (overwrite ? (matched_write_ || minimum_write_ != payload_ - c.bytes_ ||
                               maximum_write_ != payload_)
                            : (minimum_write_ || maximum_write_ || c.replaced_ ||
                               matched_write_ != payload_ - c.bytes_))))
                throw std::invalid_argument("Invalid comparison estimate");
        }
        if (estimated_skipped_ && estimated_skipped_->files_ > 1000000)
            throw std::invalid_argument("Invalid skip count");
        if (estimated_write_ && (!source_ || !destination_ || incomplete_ || !estimated_skipped_ ||
                                 !estimated_skipped_->valid(files_, payload_) ||
                                 *estimated_write_ != payload_ - estimated_skipped_->bytes_))
            throw std::invalid_argument("Invalid estimate");
    }
    void PreflightReport::merge(const PreflightReport& r)
    {

        if (r.content_)
        {
            if (!content_)
                content_.emplace();
            auto& x = *content_;
            const auto& y = *r.content_;
            for (auto field : {&ContentEstimate::created_, &ContentEstimate::identical_,
                               &ContentEstimate::different_, &ContentEstimate::unresolved_})
            {
                add((x.*field).files_, (y.*field).files_);
                add((x.*field).bytes_, (y.*field).bytes_);
            }
            add(x.source_read_, y.source_read_);
            add(x.destination_read_, y.destination_read_);
            x.complete_ &= y.complete_;
        }
        if (r.comparison_)
        {
            const auto& c = *r.comparison_;
            if (!comparison_)
                comparison_.emplace().policy_ = c.policy_;
            if (comparison_->policy_ != c.policy_)
                throw std::invalid_argument("Conflicting comparison policies");
            add(comparison_->candidates_, c.candidates_);
            add(comparison_->bytes_, c.bytes_);
            add(comparison_->replaced_, c.replaced_);
        }
        if (r.estimated_skipped_)
        {
            if (!estimated_skipped_)
                estimated_skipped_.emplace();
            add(estimated_skipped_->files_, r.estimated_skipped_->files_);
            add(estimated_skipped_->bytes_, r.estimated_skipped_->bytes_);
        }
        auto errors = r.errors_, warnings = r.warnings_;
        // Count whole groups exactly once. Never rebuild totals from retained examples.
        std::vector<const PreflightIssue*> repeated;
        for (const auto& i : r.issues_)
        {
            if (rootIssue(i) &&
                std::ranges::any_of(issues_, [&](const auto& prev)
                                    { return rootIssue(prev) && prev.key() == i.key(); }))
            {
                repeated.push_back(&i);
                --(i.severity_ == "ERROR" ? errors : warnings);
            }
        }
        add(errors_, errors);
        add(warnings_, warnings);
        add(omitted_paths_, r.omitted_paths_);
        incomplete_ |= r.incomplete_;
        truncated_ |= r.truncated_;
        groups_complete_ &= r.groups_complete_;
        destination_ |= r.destination_;
        capabilities_ |= r.capabilities_;
        if (r.available_)
            available_ = std::min(available_.value_or(*r.available_), *r.available_);
        space_ = available_.has_value();
        for (const auto& group : r.groups_)
        {
            auto count = group.count_;
            for (auto* duplicate : repeated)
                if (duplicate->key() == group.key())
                    --count;
            if (!count)
                continue;
            if (auto* current = groupFor(group.origin_, group.severity_, group.code_))
                add(current->count_, count);
        }
        for (const auto& i : r.issues_)
        {
            if (std::ranges::contains(repeated, &i))
                continue;
            if (auto* group = groupFor(i.origin_, i.severity_, i.code_))
                retain(i, *group);
        }
    }

    void PreflightReport::validateIssues(bool legacy)
    {
        auto invalid = [] { throw std::invalid_argument("Invalid preflight issue report"); };
        if (issues_.size() > issue_limit || groups_.size() > issue_group_limit)
            invalid();
        if (!truncated_ && (omittedIssues() || omitted_paths_))
            invalid();
        if (legacy)
        {
            // Old replies carry totals and examples, but no per-category counts.
            // Replay only the examples, without incrementing either total.
            groups_complete_ = !truncated_;
            auto examples = std::move(issues_);
            issues_.clear();
            for (auto& i : examples)
            {
                if (!validKey(i.severity_, i.code_))
                    invalid();
                if (!displayable(i.entry_))
                {
                    i.entry_.clear();
                    i.entry_omitted_ = true;
                    ++omitted_paths_;
                    truncated_ = true;
                    groups_complete_ = false;
                }
                if (auto* group = groupFor(i.origin_, i.severity_, i.code_))
                {
                    ++group->count_;
                    retain(i, *group);
                }
            }
        }
        const auto omitted = omittedIssues();
        std::uint64_t missing_paths{};
        for (const auto& i : issues_)
        {
            if (i.entry_omitted_)
                ++missing_paths;
            if (!validKey(i.severity_, i.code_) || !displayable(i.entry_) ||
                (i.entry_omitted_ && !i.entry_.empty()) ||
                (i.conflict_segment_ &&
                 (i.entry_.empty() || *i.conflict_segment_ > std::ranges::count(i.entry_, '/'))))
                invalid();
        }
        if (missing_paths > omitted_paths_ || omitted_paths_ - missing_paths > omitted)
            invalid();
        auto errors = errors_, warnings = warnings_;
        std::size_t retained{};
        for (auto it = groups_.begin(); it != groups_.end(); ++it)
        {
            const auto& g = *it;
            auto same = [&](const auto& x) { return g.key() == x.key(); };
            if (!validKey(g.severity_, g.code_) || !g.count_ || g.retained_ > g.count_ ||
                std::any_of(groups_.begin(), it, same) ||
                g.retained_ != static_cast<std::uint64_t>(std::ranges::count_if(issues_, same)))
                invalid();
            auto& total = g.severity_ == "ERROR" ? errors : warnings;
            if (total < g.count_)
                invalid();
            total -= g.count_;
            retained += g.retained_;
        }
        if ((groups_complete_ && (errors || warnings)) || retained != issues_.size())
            invalid();
    }
} // namespace netdisk::service::transfer
