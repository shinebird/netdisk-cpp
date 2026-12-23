#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <stdexcept>

namespace netdisk::service::grpc
{
    namespace tx = transfer;

    void encodeDigests(const tx::Digests& in, WireDigests& out)
    {
        for (auto& d : in)
        {
            auto& v = *out.Add();
            v.set_index(d.index_);
            v.set_bytes_read(d.read_);
            v.set_error(d.error_);
            v.set_sha256(d.hash_);
        }
    }
    auto decodeDigests(const WireDigests& in) -> tx::Digests
    {
        if (in.size() > static_cast<int>(tx::manifest_batch))
            throw std::invalid_argument("Too many digests");
        tx::Digests result;
        for (auto& d : in)
            result.emplace_back(d.index(), d.sha256(), d.error(), d.bytes_read());
        return result;
    }
    void encodeProgress(const transfer::PreflightProgress& r,
                        netdisk::transfer::v1::ArchivePreflightStatus& o)
    {
        o.set_preflight_id(tx::binary(r.id_, 16));
        o.set_kind(r.kind_);
        o.set_state(r.state_);
        o.set_phase(r.phase_);
        o.set_sequence(r.sequence_);
        o.set_enumerated(r.enumerated_);
        o.set_scanned(r.scanned_);
        o.set_checked(r.checked_);
        o.set_directories(r.directories_);
        o.set_files(r.files_);
        o.set_symbolic(r.symbolic_);
        o.set_hard(r.hard_);
        o.set_logical(r.logical_);
        o.set_payload(r.payload_);
        o.set_errors(r.errors_);
        o.set_warnings(r.warnings_);
        o.set_candidate_files(r.candidate_files_);
        o.set_candidate_bytes(r.candidate_bytes_);
        o.set_compared_files(r.compared_files_);
        o.set_source_hashed_bytes(r.source_hashed_bytes_);
        o.set_destination_hashed_bytes(r.destination_hashed_bytes_);
        o.set_content_version(r.content_version_);
        o.set_remote_unconfirmed(r.remote_unconfirmed_);
    }
    auto decodeProgress(const netdisk::transfer::v1::ArchivePreflightStatus& o)
        -> transfer::PreflightProgress
    {
        transfer::PreflightProgress r;
        r.id_ = tx::hex(o.preflight_id());
        r.kind_ = o.kind();
        r.state_ = o.state();
        r.phase_ = o.phase();
        r.sequence_ = o.sequence();
        r.enumerated_ = o.enumerated();
        r.scanned_ = o.scanned();
        r.checked_ = o.checked();
        r.directories_ = o.directories();
        r.files_ = o.files();
        r.symbolic_ = o.symbolic();
        r.hard_ = o.hard();
        r.logical_ = o.logical();
        r.payload_ = o.payload();
        r.errors_ = o.errors();
        r.warnings_ = o.warnings();
        r.candidate_files_ = o.candidate_files();
        r.candidate_bytes_ = o.candidate_bytes();
        r.compared_files_ = o.compared_files();
        r.source_hashed_bytes_ = o.source_hashed_bytes();
        r.destination_hashed_bytes_ = o.destination_hashed_bytes();
        r.content_version_ = o.content_version();
        r.remote_unconfirmed_ = o.remote_unconfirmed();
        return r;
    }
    void encodeReport(const transfer::PreflightReport& r,
                      netdisk::transfer::v1::ArchivePreflightReport& o)
    {
        o.Clear();

        o.set_retained_files(r.retained_files_);
        o.set_retained_bytes(r.retained_bytes_);
        if (r.delta_)
        {
            auto& e = *r.delta_;
            auto& s = e.storage_;
            auto& d = *o.mutable_delta();
            auto& a = *d.mutable_storage();
            d.set_block(e.block_);
            d.set_reason(e.reason_);
            for (auto& [k, n] : e.reasons_)
                (*d.mutable_reasons())[k] = n;
            if (s.available_bytes_)
                a.set_available_bytes(*s.available_bytes_);
            d.set_logical_bytes(e.logical_bytes_);
            d.set_reused_files(e.reused_files_);
            d.set_reused_file_bytes(e.reused_file_bytes_);
            d.set_patched_files(e.patched_files_);
            d.set_reused_blocks(e.reused_blocks_);
            d.set_reused_block_bytes(e.reused_block_bytes_);
            d.set_literal_bytes(e.literal_bytes_);
            d.set_full_transfer_files(e.full_transfer_files_);
            d.set_full_transfer_bytes(e.full_transfer_bytes_);
            d.set_fallback_files(e.fallback_files_);
            d.set_signature_bytes(e.signature_bytes_);
            d.set_instruction_bytes(e.instruction_bytes_);
            d.set_encoded_metadata_bytes(e.encoded_metadata_bytes_);
            d.set_estimated_payload_bytes(e.estimated_payload_bytes_);
            d.set_estimated_saving_bytes(e.estimated_saving_bytes_);
            d.set_preflight_exchange_bytes(e.preflight_exchange_bytes_);
            d.set_source_read_bytes(e.source_read_bytes_);
            d.set_destination_read_bytes(e.destination_read_bytes_);
            d.set_download_ranges(e.download_ranges_);
            for (auto& v : e.volumes_)
            {
                auto* volume = d.add_volumes();
                if (v.available_bytes_)
                    volume->set_available_bytes(*v.available_bytes_);
                volume->set_planned_write_bytes(v.planned_write_bytes_);
                volume->set_largest_staging_bytes(v.largest_staging_bytes_);
                volume->set_minimum_free_bytes(v.minimum_free_bytes_);
                volume->set_conservative_free_bytes(v.conservative_free_bytes_);
                volume->set_replaced_bytes(v.replaced_bytes_);
            }
            a.set_planned_write_bytes(s.planned_write_bytes_);
            a.set_largest_staging_bytes(s.largest_staging_bytes_);
            a.set_minimum_free_bytes(s.minimum_free_bytes_);
            a.set_conservative_free_bytes(s.conservative_free_bytes_);
            a.set_replaced_bytes(s.replaced_bytes_);
        }
        if (r.content_)
        {
            auto& x = *r.content_;
            auto& y = *o.mutable_content_comparison();
            y.set_version(1);
            y.set_algorithm("sha256");
            y.set_complete(x.complete_);
            y.set_source_read(x.source_read_);
            y.set_destination_read(x.destination_read_);
            y.mutable_created()->set_files(x.created_.files_);
            y.mutable_created()->set_bytes(x.created_.bytes_);
            y.mutable_identical()->set_files(x.identical_.files_);
            y.mutable_identical()->set_bytes(x.identical_.bytes_);
            y.mutable_different()->set_files(x.different_.files_);
            y.mutable_different()->set_bytes(x.different_.bytes_);
            y.mutable_unresolved()->set_files(x.unresolved_.files_);
            y.mutable_unresolved()->set_bytes(x.unresolved_.bytes_);

            if (!r.batch_token_.empty())
            {
                o.set_batch_token(tx::binary(r.batch_token_, 16));
                for (auto i : r.candidates_)
                    o.add_candidates(i);
            }
        }
        if (r.comparison_)
        {
            const auto& c = *r.comparison_;
            o.set_conflict_policy(std::string(comparisonName(c.policy_)));
            o.set_comparison_candidates(c.candidates_);
            o.set_comparison_candidate_bytes(c.bytes_);
            o.set_estimated_replaced_files(c.replaced_);
        }
        if (r.created_files_)
            o.set_estimated_created_files(*r.created_files_);
        if (r.matched_write_)
            o.set_write_bytes_if_matched(*r.matched_write_);
        if (r.minimum_write_)
            o.set_minimum_write_bytes(*r.minimum_write_);
        if (r.maximum_write_)
            o.set_maximum_write_bytes(*r.maximum_write_);
        if (r.estimated_skipped_)
        {
            o.set_skip_existing(true);
            o.mutable_estimated_skipped()->set_files(r.estimated_skipped_->files_);
            o.mutable_estimated_skipped()->set_bytes(r.estimated_skipped_->bytes_);
        }
        if (r.estimated_write_)
            o.set_estimated_write_bytes(*r.estimated_write_);
        o.set_issue_groups_complete(r.groups_complete_);
        o.set_omitted_issues(r.omittedIssues());
        o.set_omitted_paths(r.omitted_paths_);
        for (const auto& group : r.groups_)
        {
            auto* item = o.add_issue_groups();
            item->set_origin(std::string(tx::issueOriginName(group.origin_)));
            item->set_severity(group.severity_);
            item->set_code(group.code_);
            item->set_count(group.count_);
            item->set_retained(group.retained_);
        }
        o.set_directories(r.directories_);
        o.set_files(r.files_);
        o.set_symbolic(r.symbolic_);
        o.set_hard(r.hard_);
        o.set_logical(r.logical_);
        o.set_payload(r.payload_);
        o.set_saved(r.saved_);
        o.set_potential(r.potential_);
        o.set_skipped(r.skipped_);
        o.set_fallback(r.fallback_);
        o.set_errors(r.errors_);
        o.set_warnings(r.warnings_);
        o.set_scanned(r.scanned_);
        o.set_source(r.source_);
        o.set_destination(r.destination_);
        o.set_capabilities(r.capabilities_);
        o.set_space(r.space_);
        o.set_incomplete(r.incomplete_);
        o.set_truncated(r.truncated_);
        o.set_potential_known(r.potential_known_);
        o.set_status(std::string(r.status()));
        if (r.available_)
            o.set_available_bytes(*r.available_);
        for (auto& i : r.issues_)
        {
            auto* item = o.add_issues();
            item->set_severity(i.severity_);
            item->set_code(i.code_);
            item->set_entry(i.entry_);
            item->set_origin(std::string(tx::issueOriginName(i.origin_)));
            item->set_entry_omitted(i.entry_omitted_);
            if (i.expected_)
                item->set_expected(std::string(utils::filesystem::entryKindName(*i.expected_)));
            if (i.actual_)
                item->set_actual(std::string(utils::filesystem::entryKindName(*i.actual_)));
            if (i.conflict_segment_)
                item->set_conflict_segment(*i.conflict_segment_);
        }
    }
    auto decodeReport(const netdisk::transfer::v1::ArchivePreflightReport& o)
        -> transfer::PreflightReport
    {
        tx::PreflightReport r;
        r.directories_ = o.directories();
        r.files_ = o.files();
        r.symbolic_ = o.symbolic();
        r.hard_ = o.hard();
        r.logical_ = o.logical();
        r.payload_ = o.payload();
        r.saved_ = o.saved();
        r.potential_ = o.potential();
        r.skipped_ = o.skipped();
        r.fallback_ = o.fallback();
        r.errors_ = o.errors();
        r.warnings_ = o.warnings();
        r.scanned_ = o.scanned();
        r.source_ = o.source();
        r.destination_ = o.destination();
        r.capabilities_ = o.capabilities();
        r.space_ = o.space();
        r.incomplete_ = o.incomplete();
        r.truncated_ = o.truncated();
        r.potential_known_ = o.potential_known();
        if (o.has_available_bytes())
            r.available_ = o.available_bytes();
        const bool legacy = !o.has_issue_groups_complete();
        if (o.ByteSizeLong() > tx::manifest_bytes ||
            o.issues_size() > static_cast<int>(tx::issue_limit) ||
            o.issue_groups_size() > static_cast<int>(tx::issue_group_limit) ||
            (legacy && (o.issue_groups_size() || o.omitted_issues() || o.omitted_paths())))
            throw std::runtime_error("Invalid preflight response");
        for (const auto& item : o.issues())
        {
            auto& issue = r.issues_.emplace_back(item.severity(), item.code(), item.entry());
            if (legacy)
                continue;
            issue.origin_ = tx::parseIssueOrigin(item.origin());
            issue.entry_omitted_ = item.entry_omitted();
            if (!item.expected().empty())
                issue.expected_ = utils::filesystem::parseEntryKind(item.expected());
            if (!item.actual().empty())
                issue.actual_ = utils::filesystem::parseEntryKind(item.actual());
            if (item.has_conflict_segment())
                issue.conflict_segment_ = item.conflict_segment();
        }
        if (!legacy)
        {
            if (o.omitted_issues() != r.omittedIssues())
                throw std::runtime_error("Invalid preflight summary");
            r.groups_complete_ = o.issue_groups_complete();
            r.omitted_paths_ = o.omitted_paths();
            for (const auto& group : o.issue_groups())
            {
                r.groups_.emplace_back(tx::parseIssueOrigin(group.origin()), group.severity(),
                                       group.code(), group.count(), group.retained());
            }
        }
        if (o.skip_existing() != o.has_estimated_skipped())
            throw std::invalid_argument("Invalid policy");
        if (o.skip_existing())
            r.estimated_skipped_ = utils::compression::ArchiveSkipStats{
                o.estimated_skipped().files(), o.estimated_skipped().bytes()};

        if (o.has_content_comparison())
        {
            auto& y = o.content_comparison();
            auto& x = r.content_.emplace();
            if (y.version() != 1 || y.algorithm() != "sha256")
                throw std::invalid_argument("Unknown comparison");
            x.complete_ = y.complete();
            x.source_read_ = y.source_read();
            x.destination_read_ = y.destination_read();
            if (!y.has_created())
                throw std::invalid_argument("Missing counts");
            x.created_ = {y.created().files(), y.created().bytes()};
            if (!y.has_identical())
                throw std::invalid_argument("Missing counts");
            x.identical_ = {y.identical().files(), y.identical().bytes()};
            if (!y.has_different())
                throw std::invalid_argument("Missing counts");
            x.different_ = {y.different().files(), y.different().bytes()};
            if (!y.has_unresolved())
                throw std::invalid_argument("Missing counts");
            x.unresolved_ = {y.unresolved().files(), y.unresolved().bytes()};

            if (!o.batch_token().empty() || o.candidates_size())
            {
                if (o.batch_token().size() != 16 ||
                    o.candidates_size() > static_cast<int>(tx::manifest_batch))
                    throw std::invalid_argument("Invalid batch token");
                r.batch_token_ = tx::hex(o.batch_token());
                r.candidates_.assign(o.candidates().begin(), o.candidates().end());
            }
        }
        if (o.has_estimated_write_bytes())
            r.estimated_write_ = o.estimated_write_bytes();
        if (!o.conflict_policy().empty())
        {
            auto& c = r.comparison_.emplace();
            c.policy_ = utils::compression::comparisonPolicy(o.conflict_policy());
            if (!o.has_comparison_candidates())
                throw std::invalid_argument("Missing comparison count");
            c.candidates_ = o.comparison_candidates();
            if (!o.has_comparison_candidate_bytes())
                throw std::invalid_argument("Missing comparison count");
            c.bytes_ = o.comparison_candidate_bytes();
            if (!o.has_estimated_replaced_files())
                throw std::invalid_argument("Missing comparison count");
            c.replaced_ = o.estimated_replaced_files();
        }
        else if (o.has_comparison_candidates() || o.has_comparison_candidate_bytes() ||
                 o.has_estimated_replaced_files())
            throw std::invalid_argument("Unexpected comparison count");
        if (o.has_estimated_created_files())
            r.created_files_ = o.estimated_created_files();
        if (o.has_write_bytes_if_matched())
            r.matched_write_ = o.write_bytes_if_matched();
        if (o.has_minimum_write_bytes())
            r.minimum_write_ = o.minimum_write_bytes();
        if (o.has_maximum_write_bytes())
            r.maximum_write_ = o.maximum_write_bytes();
        r.retained_files_ = o.retained_files();
        r.retained_bytes_ = o.retained_bytes();
        if (o.has_delta())
        {
            auto& d = o.delta();
            auto& a = d.storage();
            auto& e = r.delta_.emplace();
            auto& s = e.storage_;
            e.block_ = d.block();
            e.reason_ = d.reason();
            for (auto& [k, n] : d.reasons())
                e.reasons_[k] = n;
            if (a.has_available_bytes())
                s.available_bytes_ = a.available_bytes();
            e.logical_bytes_ = d.logical_bytes();
            e.reused_files_ = d.reused_files();
            e.reused_file_bytes_ = d.reused_file_bytes();
            e.patched_files_ = d.patched_files();
            e.reused_blocks_ = d.reused_blocks();
            e.reused_block_bytes_ = d.reused_block_bytes();
            e.literal_bytes_ = d.literal_bytes();
            e.full_transfer_files_ = d.full_transfer_files();
            e.full_transfer_bytes_ = d.full_transfer_bytes();
            e.fallback_files_ = d.fallback_files();
            e.signature_bytes_ = d.signature_bytes();
            e.instruction_bytes_ = d.instruction_bytes();
            e.encoded_metadata_bytes_ = d.encoded_metadata_bytes();
            e.estimated_payload_bytes_ = d.estimated_payload_bytes();
            e.estimated_saving_bytes_ = d.estimated_saving_bytes();
            e.preflight_exchange_bytes_ = d.preflight_exchange_bytes();
            e.source_read_bytes_ = d.source_read_bytes();
            e.destination_read_bytes_ = d.destination_read_bytes();
            e.download_ranges_ = d.download_ranges();
            if (d.volumes_size() > 64)
                throw std::invalid_argument("Too many volumes");
            for (auto& v : d.volumes())
            {
                auto& volume = e.volumes_.emplace_back();
                if (v.has_available_bytes())
                    volume.available_bytes_ = v.available_bytes();
                volume.planned_write_bytes_ = v.planned_write_bytes();
                volume.largest_staging_bytes_ = v.largest_staging_bytes();
                volume.minimum_free_bytes_ = v.minimum_free_bytes();
                volume.conservative_free_bytes_ = v.conservative_free_bytes();
                volume.replaced_bytes_ = v.replaced_bytes();
            }
            s.planned_write_bytes_ = a.planned_write_bytes();
            s.largest_staging_bytes_ = a.largest_staging_bytes();
            s.minimum_free_bytes_ = a.minimum_free_bytes();
            s.conservative_free_bytes_ = a.conservative_free_bytes();
            s.replaced_bytes_ = a.replaced_bytes();
        }
        r.validateEstimate();
        r.validateIssues(legacy);
        if (o.status() != r.status())
            throw std::runtime_error("Invalid preflight response");
        return r;
    }
    void encodeEntries(
        const transfer::Manifest& m,
        google::protobuf::RepeatedPtrField<netdisk::transfer::v1::ArchiveManifestEntry>& a)
    {
        for (auto& e : m)
        {
            auto* o = a.Add();
            o->set_name(e.name_);
            o->set_kind(e.kind_);
            o->set_size(e.size_);
            o->set_target(e.target_);
        }
    }
    auto decodeEntries(
        const google::protobuf::RepeatedPtrField<netdisk::transfer::v1::ArchiveManifestEntry>& a)
        -> transfer::Manifest
    {
        tx::Manifest m;
        if (static_cast<std::size_t>(a.size()) > tx::manifest_batch)
            throw std::invalid_argument("Manifest too large");
        for (auto& e : a)
            m.push_back({e.name(), e.kind(), e.target(), e.size()});
        return m;
    }

    namespace incremental_wire = netdisk::transfer::v1;
    void encodeTicket(const tx::IncrementalTicket& k, incremental_wire::ArchiveIncrementalTicket& o)
    {
        o.set_plan_id(k.id_);
        o.set_ticket(k.ticket_);
        o.set_plan_sha256(k.digest_);
    }
    auto decodeTicket(const incremental_wire::ArchiveIncrementalTicket& o) -> tx::IncrementalTicket
    {
        return {o.plan_id(), o.ticket(), o.plan_sha256()};
    }
    void encodeFrame(const tx::IncrementalFrame& f, incremental_wire::ArchiveIncrementalFrame& o)
    {
        o.set_version(f.version_);
        o.set_entry_index(f.index_);
        o.set_base_bytes(f.base_size_);
        o.set_page(f.page_);
        o.set_last_page(f.last_);
        o.set_sequence(f.sequence_);
        o.set_phase(f.phase_);
        o.set_policy(f.policy_);
        o.set_method(f.method_);
        o.set_codec(f.codec_);
        o.set_directory(f.directory_);
        o.set_decisions(f.decisions_);
        o.set_resume_id(f.resume_id_);
        o.set_resume_tag(f.resume_tag_);
        o.set_resume_state(f.resume_state_);
        o.set_retained_files(f.retained_files_);
        o.set_retained_bytes(f.retained_bytes_);
        o.set_generation(f.generation_);
        o.set_resume_policy(f.resume_policy_);
        o.set_receipt_id(f.receipt_id_);
        o.set_expires_at_ms(f.expires_at_ms_);
        o.set_error(f.error_);
        if (f.estimate_)
            encodeReport(*f.estimate_, *o.mutable_estimate());
        o.set_plan_id(f.id_);
        o.set_plan_sha256(f.digest_);
        o.set_ticket(f.ticket_);

        if (f.level_)
            o.set_level(*f.level_);
        if (f.base_)
            o.set_base_path(*f.base_);
        for (auto& path : f.paths_)
            o.add_paths(path);
        encodeEntries(f.entries_, *o.mutable_entries());
        for (auto i : f.indexes_)
            o.add_indexes(i);
        encodeDigests(f.digests_, *o.mutable_digests());
    }
    auto decodeFrame(const incremental_wire::ArchiveIncrementalFrame& o) -> tx::IncrementalFrame
    {
        if ((o.version() != 1 && o.version() != 2) || o.page().size() > 147456 ||
            std::size_t(o.indexes_size()) > tx::manifest_batch ||
            o.ByteSizeLong() > tx::archive_request_bytes)
            throw std::invalid_argument("Invalid incremental request");
        tx::IncrementalFrame f;
        f.version_ = o.version();
        f.index_ = o.entry_index();
        f.base_size_ = o.base_bytes();
        f.page_ = o.page();
        f.last_ = o.last_page();
        f.sequence_ = o.sequence();
        f.phase_ = o.phase();
        f.policy_ = o.policy();
        f.method_ = o.method();
        f.codec_ = o.codec();
        f.directory_ = o.directory();
        f.decisions_ = o.decisions();
        f.resume_id_ = o.resume_id();
        f.resume_tag_ = o.resume_tag();
        f.resume_state_ = o.resume_state();
        f.retained_files_ = o.retained_files();
        f.retained_bytes_ = o.retained_bytes();
        f.generation_ = o.generation();
        f.resume_policy_ = o.resume_policy();
        f.receipt_id_ = o.receipt_id();
        f.expires_at_ms_ = o.expires_at_ms();
        f.error_ = o.error();
        f.id_ = o.plan_id();
        f.digest_ = o.plan_sha256();
        f.ticket_ = o.ticket();

        if (o.has_level())
            f.level_ = o.level();
        if (o.has_base_path())
            f.base_ = o.base_path();
        f.paths_.assign(o.paths().begin(), o.paths().end());
        f.entries_ = decodeEntries(o.entries());
        f.indexes_.assign(o.indexes().begin(), o.indexes().end());
        f.digests_ = decodeDigests(o.digests());
        if (o.has_estimate())
            f.estimate_ = std::make_shared<tx::PreflightReport>(decodeReport(o.estimate()));
        return f;
    }
    void encodeIncremental(const utils::compression::ArchiveIncrementalStats& s,
                           incremental_wire::ArchiveIncrementalStats& o)
    {
        auto counts = [](auto& g, auto* p)
        {
            p->set_files(g.files_);
            p->set_bytes(g.bytes_);
        };
        counts(s.selected_, o.mutable_selected());
        counts(s.reused_, o.mutable_reused());
        counts(s.transferred_, o.mutable_transferred());
        o.set_source_read(s.source_read_);
        o.set_destination_read(s.destination_read_);
        o.set_plan_sha256(s.plan_digest_);
        if (s.delta_)
        {
            auto& d = *o.mutable_delta();
            d.set_patched_files(s.delta_->patched_files_);
            d.set_reused_blocks(s.delta_->reused_blocks_);
            d.set_reused_bytes(s.delta_->reused_bytes_);
            d.set_literal_bytes(s.delta_->literal_bytes_);
            d.set_signature_bytes(s.delta_->signature_bytes_);
            d.set_instruction_bytes(s.delta_->instruction_bytes_);
            d.set_fallback_files(s.delta_->fallback_files_);
        }
    }
    auto decodeIncremental(const incremental_wire::ArchiveIncrementalStats& o)
        -> utils::compression::ArchiveIncrementalStats
    {
        auto counts = [](const auto& g)
        { return utils::compression::ArchiveCounts{g.files(), g.bytes()}; };
        utils::compression::ArchiveIncrementalStats s{counts(o.selected()),    counts(o.reused()),
                                                      counts(o.transferred()), o.source_read(),
                                                      o.destination_read(),    o.plan_sha256()};
        if (o.has_delta())
            s.delta_ = utils::compression::ArchiveDeltaStats{
                o.delta().patched_files(),   o.delta().reused_blocks(),
                o.delta().reused_bytes(),    o.delta().literal_bytes(),
                o.delta().signature_bytes(), o.delta().instruction_bytes(),
                o.delta().fallback_files()};
        if (!o.has_selected() || !o.has_reused() || !o.has_transferred() || !s.valid())
            throw std::invalid_argument("Invalid incremental counts");
        return s;
    }

} // namespace netdisk::service::grpc
