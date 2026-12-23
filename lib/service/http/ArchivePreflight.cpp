#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <charconv>
#include <stdexcept>

namespace netdisk::service::http
{
    namespace tx = transfer;
    namespace json = boost::json;
    static auto number(const json::value& value) -> std::uint64_t
    {
        auto& text = value.as_string();
        std::uint64_t n{};
        auto [end, ec] = std::from_chars(text.begin(), text.end(), n);
        if (ec != std::errc{} || end != text.end())
            throw std::invalid_argument("Invalid count");
        return n;
    }
    auto preflightId(std::string_view id, std::size_t count) -> std::string
    {
        if (count > 1 || (count && id.empty()))
            throw std::invalid_argument("Invalid preflight header");
        return std::string(id);
    }

    auto encodeDigests(const tx::Digests& in) -> json::array
    {
        json::array out;
        for (auto& d : in)
        {
            json::object o{
                {    "index",                d.index_},
                {"bytesRead", std::to_string(d.read_)}
            };
            if (!d.error_.empty())
                o["error"] = d.error_;
            else
                o["sha256"] = tx::hex(d.hash_);
            out.emplace_back(std::move(o));
        }
        return out;
    }
    auto decodeDigests(const json::array& in) -> tx::Digests
    {
        if (in.size() > tx::manifest_batch)
            throw std::invalid_argument("Too many digests");
        tx::Digests out;
        for (auto& v : in)
        {
            auto& o = v.as_object();
            if (o.size() != 3 || o.contains("sha256") == o.contains("error"))
                throw std::invalid_argument("Invalid digest");
            auto& d = out.emplace_back();
            d.index_ = o.at("index").to_number<std::uint32_t>();
            d.read_ = number(o.at("bytesRead"));
            if (o.contains("error"))
                d.error_ = o.at("error").as_string();
            else
                d.hash_ = tx::binary(o.at("sha256").as_string(), 32);
        }
        return out;
    }
    auto decodeIndexes(const json::array& in) -> tx::Indexes
    {
        if (in.size() > tx::manifest_batch)
            throw std::invalid_argument("Too many indexes");
        tx::Indexes out;
        for (auto& v : in)
            out.push_back(v.to_number<std::uint32_t>());
        return out;
    }
    auto encodeProgress(const transfer::PreflightProgress& r) -> boost::json::object
    {
        json::object o;
        o["preflightId"] = r.id_;
        o["kind"] = r.kind_;
        o["state"] = r.state_;
        o["phase"] = r.phase_;
        o["sequence"] = std::to_string(r.sequence_);
        o["enumerated"] = std::to_string(r.enumerated_);
        o["scanned"] = std::to_string(r.scanned_);
        o["checked"] = std::to_string(r.checked_);
        o["directories"] = std::to_string(r.directories_);
        o["files"] = std::to_string(r.files_);
        o["symbolicLinks"] = std::to_string(r.symbolic_);
        o["hardLinks"] = std::to_string(r.hard_);
        o["logicalBytes"] = std::to_string(r.logical_);
        o["payloadBytes"] = std::to_string(r.payload_);
        o["errors"] = std::to_string(r.errors_);
        o["warnings"] = std::to_string(r.warnings_);
        o["contentVersion"] = r.content_version_;
        o["candidateFiles"] = std::to_string(r.candidate_files_);
        o["candidateBytes"] = std::to_string(r.candidate_bytes_);
        o["comparedFiles"] = std::to_string(r.compared_files_);
        o["sourceHashedBytes"] = std::to_string(r.source_hashed_bytes_);
        o["destinationHashedBytes"] = std::to_string(r.destination_hashed_bytes_);
        o["remoteUnconfirmed"] = r.remote_unconfirmed_;
        return o;
    }
    auto decodeProgress(const boost::json::object& o) -> transfer::PreflightProgress
    {
        transfer::PreflightProgress r;
        r.id_ = o.at("preflightId").as_string();
        r.kind_ = o.at("kind").as_string();
        r.state_ = o.at("state").as_string();
        r.phase_ = o.at("phase").as_string();
        r.sequence_ = number(o.at("sequence"));
        r.enumerated_ = number(o.at("enumerated"));
        r.scanned_ = number(o.at("scanned"));
        r.checked_ = number(o.at("checked"));
        r.directories_ = number(o.at("directories"));
        r.files_ = number(o.at("files"));
        r.symbolic_ = number(o.at("symbolicLinks"));
        r.hard_ = number(o.at("hardLinks"));
        r.logical_ = number(o.at("logicalBytes"));
        r.payload_ = number(o.at("payloadBytes"));
        r.errors_ = number(o.at("errors"));
        r.warnings_ = number(o.at("warnings"));
        r.content_version_ =
            o.contains("contentVersion") ? o.at("contentVersion").to_number<unsigned>() : 0;
        if (r.content_version_)
        {
            r.candidate_files_ = number(o.at("candidateFiles"));
            r.candidate_bytes_ = number(o.at("candidateBytes"));
            r.compared_files_ = number(o.at("comparedFiles"));
            r.source_hashed_bytes_ = number(o.at("sourceHashedBytes"));
            r.destination_hashed_bytes_ = number(o.at("destinationHashedBytes"));
        }
        r.remote_unconfirmed_ = o.at("remoteUnconfirmed").as_bool();
        return r;
    }
    auto encodeReport(const transfer::PreflightReport& r) -> boost::json::object
    {
        boost::json::object o;
        o["directories"] = std::to_string(r.directories_);
        o["files"] = std::to_string(r.files_);
        o["symbolicLinks"] = std::to_string(r.symbolic_);
        o["hardLinks"] = std::to_string(r.hard_);
        o["logicalBytes"] = std::to_string(r.logical_);
        o["payloadBytes"] = std::to_string(r.payload_);
        o["savedBytes"] = std::to_string(r.saved_);
        o["potentialSavedBytes"] = std::to_string(r.potential_);
        o["skipped"] = std::to_string(r.skipped_);
        o["fallbackBytes"] = std::to_string(r.fallback_);
        o["errors"] = std::to_string(r.errors_);
        o["warnings"] = std::to_string(r.warnings_);
        o["scanned"] = std::to_string(r.scanned_);
        o["sourceChecked"] = r.source_;
        o["destinationChecked"] = r.destination_;
        o["capabilitiesChecked"] = r.capabilities_;
        o["spaceChecked"] = r.space_;
        o["incomplete"] = r.incomplete_;
        o["truncated"] = r.truncated_;
        o["potentialKnown"] = r.potential_known_;
        o["status"] = r.status();
        if (r.available_)
            o["availableBytes"] = std::to_string(*r.available_);

        if (r.content_)
        {
            auto& x = *r.content_;
            json::object y{
                {        "version",                                   1},
                {      "algorithm",                            "sha256"},
                {       "complete",                         x.complete_},
                {     "sourceRead",      std::to_string(x.source_read_)},
                {"destinationRead", std::to_string(x.destination_read_)}
            };
            auto counts = [](auto& b)
            {
                return json::object{
                    {"files", std::to_string(b.files_)},
                    {"bytes", std::to_string(b.bytes_)}
                };
            };
            y["created"] = counts(x.created_);
            y["identical"] = counts(x.identical_);
            y["different"] = counts(x.different_);
            y["unresolved"] = counts(x.unresolved_);

            o["contentComparison"] = std::move(y);
            if (r.estimated_write_)
                o["estimatedWriteBytes"] = std::to_string(*r.estimated_write_);
            if (!r.batch_token_.empty())
            {
                o["batchToken"] = r.batch_token_;
                o["candidates"] = json::value_from(r.candidates_);
            }
        }
        if (r.comparison_)
        {
            const auto& c = *r.comparison_;
            o["conflictPolicy"] = comparisonName(c.policy_);
            o["comparisonCandidates"] = std::to_string(c.candidates_);
            o["comparisonCandidateBytes"] = std::to_string(c.bytes_);
            o["estimatedReplacedFiles"] = std::to_string(c.replaced_);
        }
        if (r.created_files_)
            o["estimatedCreatedFiles"] = std::to_string(*r.created_files_);
        if (r.matched_write_)
            o["writeBytesIfMatched"] = std::to_string(*r.matched_write_);
        if (r.minimum_write_)
            o["minimumWriteBytes"] = std::to_string(*r.minimum_write_);
        if (r.maximum_write_)
            o["maximumWriteBytes"] = std::to_string(*r.maximum_write_);
        if (r.estimated_skipped_)
        {
            o["conflictPolicy"] = "skip";
            o["estimatedSkippedFiles"] = std::to_string(r.estimated_skipped_->files_);
            o["estimatedSkippedBytes"] = std::to_string(r.estimated_skipped_->bytes_);
            if (r.estimated_write_)
                o["estimatedWriteBytes"] = std::to_string(*r.estimated_write_);
        }
        o["issueGroupsComplete"] = r.groups_complete_;
        o["omittedIssues"] = std::to_string(r.omittedIssues());
        o["omittedPaths"] = std::to_string(r.omitted_paths_);
        auto& groups = o["issueGroups"].emplace_array();
        for (const auto& group : r.groups_)
        {
            groups.emplace_back(json::object{
                {  "origin", tx::issueOriginName(group.origin_)},
                {"severity",                    group.severity_},
                {    "code",                        group.code_},
                {   "count",       std::to_string(group.count_)},
                {"retained",    std::to_string(group.retained_)}
            });
        }
        auto& issues = o["issues"].emplace_array();
        for (const auto& i : r.issues_)
        {
            json::object item{
                {    "severity",                    i.severity_},
                {        "code",                        i.code_},
                {       "entry",                       i.entry_},
                {      "origin", tx::issueOriginName(i.origin_)},
                {"entryOmitted",               i.entry_omitted_}
            };
            if (i.expected_)
                item["expected"] = utils::filesystem::entryKindName(*i.expected_);
            if (i.actual_)
                item["actual"] = utils::filesystem::entryKindName(*i.actual_);
            if (i.conflict_segment_)
                item["conflictSegment"] = *i.conflict_segment_;
            issues.emplace_back(std::move(item));
        }
        return o;
    }
    auto decodeReport(const boost::json::object& o) -> transfer::PreflightReport
    {
        tx::PreflightReport r;
        r.directories_ = number(o.at("directories"));
        r.files_ = number(o.at("files"));
        r.symbolic_ = number(o.at("symbolicLinks"));
        r.hard_ = number(o.at("hardLinks"));
        r.logical_ = number(o.at("logicalBytes"));
        r.payload_ = number(o.at("payloadBytes"));
        r.saved_ = number(o.at("savedBytes"));
        r.potential_ = number(o.at("potentialSavedBytes"));
        r.skipped_ = number(o.at("skipped"));
        r.fallback_ = number(o.at("fallbackBytes"));
        r.errors_ = number(o.at("errors"));
        r.warnings_ = number(o.at("warnings"));
        r.scanned_ = number(o.at("scanned"));
        r.source_ = o.at("sourceChecked").as_bool();
        r.destination_ = o.at("destinationChecked").as_bool();
        r.capabilities_ = o.at("capabilitiesChecked").as_bool();
        r.space_ = o.at("spaceChecked").as_bool();
        r.incomplete_ = o.at("incomplete").as_bool();
        r.truncated_ = o.at("truncated").as_bool();
        r.potential_known_ = o.at("potentialKnown").as_bool();
        if (auto* n = o.if_contains("availableBytes"))
            r.available_ = number(*n);
        const bool legacy = !o.contains("issueGroupsComplete");
        if (o.at("issues").as_array().size() > tx::issue_limit ||
            (legacy && (o.contains("issueGroups") || o.contains("omittedIssues") ||
                        o.contains("omittedPaths"))))
            throw std::runtime_error("Invalid preflight response");
        for (const auto& item : o.at("issues").as_array())
        {
            const auto& i = item.as_object();
            auto& issue = r.issues_.emplace_back(std::string(i.at("severity").as_string()),
                                                 std::string(i.at("code").as_string()),
                                                 std::string(i.at("entry").as_string()));
            if (legacy)
                continue;
            issue.origin_ = tx::parseIssueOrigin(i.at("origin").as_string());
            issue.entry_omitted_ = i.at("entryOmitted").as_bool();
            if (const auto* v = i.if_contains("expected"))
                issue.expected_ = utils::filesystem::parseEntryKind(v->as_string());
            if (const auto* v = i.if_contains("actual"))
                issue.actual_ = utils::filesystem::parseEntryKind(v->as_string());
            if (const auto* v = i.if_contains("conflictSegment"))
                issue.conflict_segment_ = v->to_number<std::uint32_t>();
        }
        if (!legacy)
        {
            const auto& groups = o.at("issueGroups").as_array();
            if (groups.size() > tx::issue_group_limit ||
                number(o.at("omittedIssues")) != r.omittedIssues())
                throw std::runtime_error("Invalid preflight summary");
            r.groups_complete_ = o.at("issueGroupsComplete").as_bool();
            r.omitted_paths_ = number(o.at("omittedPaths"));
            for (const auto& group : groups)
            {
                r.groups_.emplace_back(tx::parseIssueOrigin(group.at("origin").as_string()),
                                       std::string(group.at("severity").as_string()),
                                       std::string(group.at("code").as_string()),
                                       number(group.at("count")), number(group.at("retained")));
            }
        }

        if (auto* v = o.if_contains("contentComparison"))
        {
            auto& y = v->as_object();
            auto& x = r.content_.emplace();
            if (y.at("version") != 1 || y.at("algorithm") != "sha256")
                throw std::invalid_argument("Unknown comparison");
            x.complete_ = y.at("complete").as_bool();
            x.source_read_ = number(y.at("sourceRead"));
            x.destination_read_ = number(y.at("destinationRead"));
            auto counts = [](auto& b)
            {
                return utils::compression::ArchiveCounts{number(b.at("files")),
                                                         number(b.at("bytes"))};
            };
            x.created_ = counts(y.at("created"));
            x.identical_ = counts(y.at("identical"));
            x.different_ = counts(y.at("different"));
            x.unresolved_ = counts(y.at("unresolved"));

            if (auto* n = o.if_contains("estimatedWriteBytes"))
                r.estimated_write_ = number(*n);
            if (o.contains("batchToken") || o.contains("candidates"))
            {
                r.batch_token_ = o.at("batchToken").as_string();
                (void)tx::binary(r.batch_token_, 16);
                r.candidates_ = decodeIndexes(o.at("candidates").as_array());
            }
        }
        if (o.contains("conflictPolicy") && o.at("conflictPolicy") == "skip")
        {
            r.estimated_skipped_ = utils::compression::ArchiveSkipStats{
                number(o.at("estimatedSkippedFiles")), number(o.at("estimatedSkippedBytes"))};
            if (auto v = o.if_contains("estimatedWriteBytes"))
                r.estimated_write_ = number(*v);
        }
        else if (o.contains("estimatedSkippedFiles") || o.contains("estimatedSkippedBytes") ||
                 (o.contains("estimatedWriteBytes") && !r.content_))
            throw std::invalid_argument("Unexpected estimate");
        if (o.contains("conflictPolicy") && !r.estimated_skipped_)
        {
            auto& c = r.comparison_.emplace();
            c.policy_ = utils::compression::comparisonPolicy(
                std::string_view(o.at("conflictPolicy").as_string()));
            c.candidates_ = number(o.at("comparisonCandidates"));
            c.bytes_ = number(o.at("comparisonCandidateBytes"));
            c.replaced_ = number(o.at("estimatedReplacedFiles"));
        }
        else if (o.contains("comparisonCandidates") || o.contains("comparisonCandidateBytes") ||
                 o.contains("estimatedReplacedFiles"))
            throw std::invalid_argument("Unexpected comparison count");
        if (o.contains("estimatedCreatedFiles"))
            r.created_files_ = number(o.at("estimatedCreatedFiles"));
        if (o.contains("writeBytesIfMatched"))
            r.matched_write_ = number(o.at("writeBytesIfMatched"));
        if (o.contains("minimumWriteBytes"))
            r.minimum_write_ = number(o.at("minimumWriteBytes"));
        if (o.contains("maximumWriteBytes"))
            r.maximum_write_ = number(o.at("maximumWriteBytes"));
        r.validateEstimate();
        r.validateIssues(legacy);
        if (std::string_view(o.at("status").as_string()) != r.status())
            throw std::runtime_error("Invalid preflight response");
        return r;
    }
    auto encodeEntries(const transfer::Manifest& m) -> boost::json::array
    {
        boost::json::array a;
        for (auto& e : m)
            a.emplace_back(json::object{
                {  "name",                 e.name_},
                {  "kind",                 e.kind_},
                {  "size", std::to_string(e.size_)},
                {"target",               e.target_}
            });
        return a;
    }
    auto decodeEntries(const boost::json::array& a) -> transfer::Manifest
    {
        tx::Manifest m;
        if (static_cast<std::size_t>(a.size()) > tx::manifest_batch)
            throw std::invalid_argument("Manifest too large");
        for (auto& value : a)
        {
            auto& o = value.as_object();
            m.push_back({std::string(o.at("name").as_string()),
                         std::string(o.at("kind").as_string()),
                         std::string(o.at("target").as_string()), number(o.at("size"))});
        }
        return m;
    }
} // namespace netdisk::service::http
