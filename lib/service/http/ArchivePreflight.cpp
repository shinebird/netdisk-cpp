#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <charconv>
#include <stdexcept>

#include <openssl/evp.h>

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

        if (r.retained_files_)
        {
            o["retainedFiles"] = std::to_string(r.retained_files_);
            o["retainedBytes"] = std::to_string(r.retained_bytes_);
        }
        if (r.delta_)
        {
            auto& e = *r.delta_;
            auto& s = e.storage_;
            auto& d = o["delta"].emplace_object();
            auto& a = o["storage"].emplace_object();
            d["block"] = e.block_;
            d["complete"] = true;
            d["reason"] = e.reason_;
            auto& reasons = d["reasons"].emplace_object();
            for (auto& [k, n] : e.reasons_)
                reasons[k] = std::to_string(n);
            if (s.available_bytes_)
                a["availableBytes"] = std::to_string(*s.available_bytes_);
            o["estimatedWriteBytes"] = std::to_string(s.planned_write_bytes_);
            d["logicalBytes"] = std::to_string(e.logical_bytes_);
            d["reusedFiles"] = std::to_string(e.reused_files_);
            d["reusedFileBytes"] = std::to_string(e.reused_file_bytes_);
            d["patchedFiles"] = std::to_string(e.patched_files_);
            d["reusedBlocks"] = std::to_string(e.reused_blocks_);
            d["reusedBlockBytes"] = std::to_string(e.reused_block_bytes_);
            d["literalBytes"] = std::to_string(e.literal_bytes_);
            d["fullTransferFiles"] = std::to_string(e.full_transfer_files_);
            d["fullTransferBytes"] = std::to_string(e.full_transfer_bytes_);
            d["fallbackFiles"] = std::to_string(e.fallback_files_);
            d["signatureBytes"] = std::to_string(e.signature_bytes_);
            d["instructionBytes"] = std::to_string(e.instruction_bytes_);
            d["encodedMetadataBytes"] = std::to_string(e.encoded_metadata_bytes_);
            d["estimatedPayloadBytes"] = std::to_string(e.estimated_payload_bytes_);
            d["estimatedSavingBytes"] = std::to_string(e.estimated_saving_bytes_);
            d["preflightExchangeBytes"] = std::to_string(e.preflight_exchange_bytes_);
            d["sourceReadBytes"] = std::to_string(e.source_read_bytes_);
            d["destinationReadBytes"] = std::to_string(e.destination_read_bytes_);
            d["downloadRanges"] = std::to_string(e.download_ranges_);
            auto& volumes = a["volumes"].emplace_array();
            for (auto& v : e.volumes_)
            {
                auto& volume = volumes.emplace_back(nullptr).emplace_object();
                if (v.available_bytes_)
                    volume["availableBytes"] = std::to_string(*v.available_bytes_);
                volume["plannedWriteBytes"] = std::to_string(v.planned_write_bytes_);
                volume["largestStagingBytes"] = std::to_string(v.largest_staging_bytes_);
                volume["minimumFreeBytes"] = std::to_string(v.minimum_free_bytes_);
                volume["conservativeFreeBytes"] = std::to_string(v.conservative_free_bytes_);
                volume["replacedBytes"] = std::to_string(v.replaced_bytes_);
            }
            a["plannedWriteBytes"] = std::to_string(s.planned_write_bytes_);
            a["largestStagingBytes"] = std::to_string(s.largest_staging_bytes_);
            a["minimumFreeBytes"] = std::to_string(s.minimum_free_bytes_);
            a["conservativeFreeBytes"] = std::to_string(s.conservative_free_bytes_);
            a["replacedBytes"] = std::to_string(s.replaced_bytes_);
        }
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
                 (o.contains("estimatedWriteBytes") && !r.content_ && !o.contains("delta")))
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
        if (o.contains("retainedFiles"))
        {
            r.retained_files_ = number(o.at("retainedFiles"));
            r.retained_bytes_ = number(o.at("retainedBytes"));
        }
        if (o.contains("maximumWriteBytes"))
            r.maximum_write_ = number(o.at("maximumWriteBytes"));
        if (o.contains("delta"))
        {
            auto& d = o.at("delta").as_object();
            auto& a = o.at("storage").as_object();
            if (!d.at("complete").as_bool())
                throw std::invalid_argument("Incomplete estimate");
            auto& e = r.delta_.emplace();
            auto& s = e.storage_;
            e.block_ = d.at("block").as_bool();
            e.reason_ = d.at("reason").as_string();
            for (auto& item : d.at("reasons").as_object())
                e.reasons_[std::string(item.key())] = number(item.value());
            if (auto n = a.if_contains("availableBytes"))
                s.available_bytes_ = number(*n);
            r.estimated_write_ = number(o.at("estimatedWriteBytes"));
            e.logical_bytes_ = number(d.at("logicalBytes"));
            e.reused_files_ = number(d.at("reusedFiles"));
            e.reused_file_bytes_ = number(d.at("reusedFileBytes"));
            e.patched_files_ = number(d.at("patchedFiles"));
            e.reused_blocks_ = number(d.at("reusedBlocks"));
            e.reused_block_bytes_ = number(d.at("reusedBlockBytes"));
            e.literal_bytes_ = number(d.at("literalBytes"));
            e.full_transfer_files_ = number(d.at("fullTransferFiles"));
            e.full_transfer_bytes_ = number(d.at("fullTransferBytes"));
            e.fallback_files_ = number(d.at("fallbackFiles"));
            e.signature_bytes_ = number(d.at("signatureBytes"));
            e.instruction_bytes_ = number(d.at("instructionBytes"));
            e.encoded_metadata_bytes_ = number(d.at("encodedMetadataBytes"));
            e.estimated_payload_bytes_ = number(d.at("estimatedPayloadBytes"));
            e.estimated_saving_bytes_ = number(d.at("estimatedSavingBytes"));
            e.preflight_exchange_bytes_ = number(d.at("preflightExchangeBytes"));
            e.source_read_bytes_ = number(d.at("sourceReadBytes"));
            e.destination_read_bytes_ = number(d.at("destinationReadBytes"));
            e.download_ranges_ = number(d.at("downloadRanges"));
            if (a.at("volumes").as_array().size() > 64)
                throw std::invalid_argument("Too many volumes");
            for (auto& v : a.at("volumes").as_array())
            {
                auto& volume = e.volumes_.emplace_back();
                if (auto n = v.as_object().if_contains("availableBytes"))
                    volume.available_bytes_ = number(*n);
                volume.planned_write_bytes_ = number(v.at("plannedWriteBytes"));
                volume.largest_staging_bytes_ = number(v.at("largestStagingBytes"));
                volume.minimum_free_bytes_ = number(v.at("minimumFreeBytes"));
                volume.conservative_free_bytes_ = number(v.at("conservativeFreeBytes"));
                volume.replaced_bytes_ = number(v.at("replacedBytes"));
            }
            s.planned_write_bytes_ = number(a.at("plannedWriteBytes"));
            s.largest_staging_bytes_ = number(a.at("largestStagingBytes"));
            s.minimum_free_bytes_ = number(a.at("minimumFreeBytes"));
            s.conservative_free_bytes_ = number(a.at("conservativeFreeBytes"));
            s.replaced_bytes_ = number(a.at("replacedBytes"));
        }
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

    auto encodeTicket(const tx::IncrementalTicket& k) -> json::object
    {
        return {
            {    "planId",     tx::hex(k.id_)},
            {    "ticket", tx::hex(k.ticket_)},
            {"planSha256", tx::hex(k.digest_)}
        };
    }
    auto decodeTicket(const json::object& o) -> tx::IncrementalTicket
    {
        if (o.size() != 3)
            throw std::invalid_argument("Invalid ticket");
        return {tx::binary(o.at("planId").as_string(), 16),
                tx::binary(o.at("ticket").as_string(), 16),
                tx::binary(o.at("planSha256").as_string(), 32)};
    }
    static auto base64Page(std::string_view page) -> std::string
    {
        std::string out(4 * ((page.size() + 2) / 3) + 1, 0);
        int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                reinterpret_cast<const unsigned char*>(page.data()),
                                static_cast<int>(page.size()));
        if (n < 0)
            throw std::invalid_argument("Invalid delta encoding");
        out.resize(n);
        return out;
    }
    auto encodeFrame(const tx::IncrementalFrame& f) -> json::object
    {
        json::object o{
            { "version",  f.version_},
            {"sequence", f.sequence_}
        };
        if (f.hasPage())
        {
            o["entryIndex"] = f.index_;
            o["baseBytes"] = std::to_string(f.base_size_);
            o["page"] = base64Page(f.page_);
            o["lastPage"] = f.last_;
        }
        if (!f.phase_.empty())
            o["phase"] = f.phase_;
        if (!f.policy_.empty())
            o["policy"] = f.policy_;
        if (!f.method_.empty())
            o["method"] = f.method_;
        if (!f.codec_.empty())
            o["codec"] = f.codec_;
        if (!f.directory_.empty())
            o["directory"] = f.directory_;
        if (!f.resume_id_.empty())
            o["resumeId"] = f.resume_id_;
        if (!f.resume_tag_.empty())
            o["resumeTag"] = tx::hex(f.resume_tag_);
        if (!f.receipt_id_.empty())
            o["receiptId"] = f.receipt_id_;
        if (!f.resume_policy_.empty())
            o["resumePolicy"] = f.resume_policy_;
        if (!f.resume_state_.empty())
        {
            o["resumeState"] = f.resume_state_;
            o["retainedFiles"] = std::to_string(f.retained_files_);
            o["retainedBytes"] = std::to_string(f.retained_bytes_);
            o["generation"] = std::to_string(f.generation_);
            o["expiresAtMs"] = f.expires_at_ms_;
        }
        if (!f.decisions_.empty())
            o["decisions"] = f.decisions_;
        if (!f.error_.empty())
            o["error"] = f.error_;
        if (!f.id_.empty())
            o["planId"] = tx::hex(f.id_);
        if (!f.digest_.empty())
            o["planSha256"] = tx::hex(f.digest_);
        if (!f.ticket_.empty())
            o["ticket"] = tx::hex(f.ticket_);

        if (f.level_)
            o["level"] = *f.level_;
        if (f.base_)
            o["basePath"] = *f.base_;
        if (!f.paths_.empty())
            o["paths"] = json::value_from(f.paths_);
        if (!f.entries_.empty())
            o["entries"] = encodeEntries(f.entries_);
        if (!f.indexes_.empty())
            o["indexes"] = json::value_from(f.indexes_);
        if (!f.digests_.empty())
            o["digests"] = encodeDigests(f.digests_);
        if (f.estimate_)
            o["estimate"] = encodeReport(*f.estimate_);
        return o;
    }
    auto decodeFrame(const json::object& o) -> tx::IncrementalFrame
    {
        tx::IncrementalFrame f;
        if (auto v = o.if_contains("resumeId"))
            f.resume_id_ = v->as_string();
        if (auto v = o.if_contains("resumeTag"))
            f.resume_tag_ = tx::binary(v->as_string(), 32);
        if (auto v = o.if_contains("receiptId"))
            f.receipt_id_ = v->as_string();
        if (auto v = o.if_contains("resumePolicy"))
            f.resume_policy_ = v->as_string();
        if (auto v = o.if_contains("resumeState"))
        {
            f.resume_state_ = v->as_string();
            f.retained_files_ = number(o.at("retainedFiles"));
            f.retained_bytes_ = number(o.at("retainedBytes"));
            f.generation_ = number(o.at("generation"));
            f.expires_at_ms_ = o.at("expiresAtMs").to_number<std::int64_t>();
        }
        f.version_ = o.at("version").to_number<unsigned>();
        if (f.version_ != 1 && f.version_ != 2)
            throw std::invalid_argument("Unsupported incremental version");
        if (o.contains("page") || o.contains("entryIndex") || o.contains("baseBytes") ||
            o.contains("lastPage"))
        {
            f.index_ = o.at("entryIndex").to_number<std::uint32_t>();
            f.base_size_ = number(o.at("baseBytes"));
            f.last_ = o.at("lastPage").as_bool();
            std::string_view encoded = o.at("page").as_string();
            if ((f.version_ != 2 && f.resume_id_.empty()) || encoded.size() > 196608 ||
                encoded.size() % 4)
                throw std::invalid_argument("Invalid delta page");
            if (!encoded.empty())
            {
                f.page_.resize(encoded.size() / 4 * 3);
                int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(f.page_.data()),
                                        reinterpret_cast<const unsigned char*>(encoded.data()),
                                        static_cast<int>(encoded.size()));
                if (n < 3)
                    throw std::invalid_argument("Invalid delta page");
                f.page_.resize(n - encoded.ends_with("=") - encoded.ends_with("=="));
                if (base64Page(f.page_) != encoded)
                    throw std::invalid_argument("Invalid delta page");
            }
        }
        f.sequence_ = o.at("sequence").to_number<std::uint64_t>();
        if (o.contains("phase"))
            f.phase_ = o.at("phase").as_string();
        if (o.contains("policy"))
            f.policy_ = o.at("policy").as_string();
        if (o.contains("method"))
            f.method_ = o.at("method").as_string();
        if (o.contains("codec"))
            f.codec_ = o.at("codec").as_string();
        if (o.contains("directory"))
            f.directory_ = o.at("directory").as_string();
        if (o.contains("decisions"))
            f.decisions_ = o.at("decisions").as_string();
        if (o.contains("error"))
            f.error_ = o.at("error").as_string();
        if (o.contains("planId"))
            f.id_ = tx::binary(o.at("planId").as_string(), 16);
        if (o.contains("planSha256"))
            f.digest_ = tx::binary(o.at("planSha256").as_string(), 32);
        if (o.contains("ticket"))
            f.ticket_ = tx::binary(o.at("ticket").as_string(), 16);

        if (o.contains("level"))
            f.level_ = o.at("level").to_number<int>();
        if (o.contains("basePath"))
            f.base_ = o.at("basePath").as_string();
        if (o.contains("paths"))
            f.paths_ = json::value_to<std::vector<std::string>>(o.at("paths"));
        if (o.contains("entries"))
            f.entries_ = decodeEntries(o.at("entries").as_array());
        if (o.contains("indexes"))
            f.indexes_ = decodeIndexes(o.at("indexes").as_array());
        if (o.contains("digests"))
            f.digests_ = decodeDigests(o.at("digests").as_array());
        if (auto s = o.if_contains("estimate"))
            f.estimate_ = std::make_shared<tx::PreflightReport>(decodeReport(s->as_object()));
        return f;
    }
    auto encodeIncremental(const utils::compression::ArchiveIncrementalStats& s) -> json::object
    {
        auto counts = [](auto& g)
        {
            return json::object{
                {"files", std::to_string(g.files_)},
                {"bytes", std::to_string(g.bytes_)}
            };
        };
        json::object result{
            {       "selected",                 counts(s.selected_)},
            {         "reused",                   counts(s.reused_)},
            {    "transferred",              counts(s.transferred_)},
            {     "sourceRead",      std::to_string(s.source_read_)},
            {"destinationRead", std::to_string(s.destination_read_)},
            {     "planSha256",             tx::hex(s.plan_digest_)}
        };
        if (s.delta_)
        {
            json::object d;
            d["patchedFiles"] = std::to_string(s.delta_->patched_files_);
            d["reusedBlocks"] = std::to_string(s.delta_->reused_blocks_);
            d["reusedBytes"] = std::to_string(s.delta_->reused_bytes_);
            d["literalBytes"] = std::to_string(s.delta_->literal_bytes_);
            d["signatureBytes"] = std::to_string(s.delta_->signature_bytes_);
            d["instructionBytes"] = std::to_string(s.delta_->instruction_bytes_);
            d["fallbackFiles"] = std::to_string(s.delta_->fallback_files_);
            result["delta"] = std::move(d);
        }
        return result;
    }
    auto decodeIncremental(const json::object& o) -> utils::compression::ArchiveIncrementalStats
    {
        auto counts = [&](const char* name)
        {
            auto& g = o.at(name).as_object();
            return utils::compression::ArchiveCounts{number(g.at("files")), number(g.at("bytes"))};
        };
        utils::compression::ArchiveIncrementalStats s{
            counts("selected"),
            counts("reused"),
            counts("transferred"),
            number(o.at("sourceRead")),
            number(o.at("destinationRead")),
            tx::binary(o.at("planSha256").as_string(), 32)};
        if (auto* v = o.if_contains("delta"))
        {
            const auto& d = v->as_object();
            s.delta_ = utils::compression::ArchiveDeltaStats{
                number(d.at("patchedFiles")),   number(d.at("reusedBlocks")),
                number(d.at("reusedBytes")),    number(d.at("literalBytes")),
                number(d.at("signatureBytes")), number(d.at("instructionBytes")),
                number(d.at("fallbackFiles"))};
        }
        if (!s.valid())
            throw std::invalid_argument("Invalid incremental counts");
        return s;
    }

} // namespace netdisk::service::http
