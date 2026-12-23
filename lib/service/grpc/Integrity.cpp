#include "netdisk-cpp/service/grpc/Integrity.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

namespace netdisk::service::grpc::integrity_wire
{
    namespace tx = transfer;
    using ig::require;
    void encode(const ig::Progress& r, pb::IntegrityProgress& o)
    {
        o.set_verification_id(tx::binary(r.id_, 16));
        o.set_phase(r.phase_);
        o.set_state(r.state_);
        o.set_result(r.result_);
        o.set_sequence(r.sequence_);
        o.set_source_entries(r.source_entries_);
        o.set_destination_entries(r.destination_entries_);
        o.set_candidate_files(r.candidate_files_);
        o.set_compared_files(r.compared_files_);
        o.set_source_hashed_bytes(r.source_hashed_bytes_);
        o.set_destination_hashed_bytes(r.destination_hashed_bytes_);
        o.set_differences(r.differences_);
        o.set_errors(r.errors_);
    }
    auto decode(const pb::IntegrityProgress& o) -> ig::Progress
    {
        ig::Progress r;
        r.id_ = tx::hex(o.verification_id());
        r.state_ = o.state();
        r.phase_ = o.phase();
        r.sequence_ = o.sequence();
        r.result_ = o.result();
        r.source_entries_ = o.source_entries();
        r.destination_entries_ = o.destination_entries();
        r.candidate_files_ = o.candidate_files();
        r.compared_files_ = o.compared_files();
        r.source_hashed_bytes_ = o.source_hashed_bytes();
        r.destination_hashed_bytes_ = o.destination_hashed_bytes();
        r.differences_ = o.differences();
        r.errors_ = o.errors();
        return r;
    }
    void encode(const ig::Report& r, pb::IntegrityReport& o)
    {
        o.set_version(1);
        o.set_result(r.result());
        o.set_complete(!r.errors_);
        o.set_truncated(r.truncated_);
        o.set_algorithm("sha256");
        o.set_actual_sha256(r.actual_);
        o.set_source_entries(r.source_entries_);
        o.set_destination_entries(r.destination_entries_);
        o.set_candidate_files(r.candidate_files_);
        o.set_compared_files(r.compared_files_);
        o.set_source_hashed_bytes(r.source_hashed_bytes_);
        o.set_destination_hashed_bytes(r.destination_hashed_bytes_);
        o.set_differences(r.differences_);
        o.set_errors(r.errors_);
        o.set_source_files(r.source_files_);
        o.set_destination_files(r.destination_files_);
        o.set_source_directories(r.source_directories_);
        o.set_destination_directories(r.destination_directories_);
        o.set_matched_files(r.matched_files_);
        o.set_missing_files(r.missing_files_);
        o.set_extra_files(r.extra_files_);
        o.set_size_mismatches(r.size_mismatches_);
        o.set_type_mismatches(r.type_mismatches_);
        o.set_content_mismatches(r.content_mismatches_);
        o.set_link_mismatches(r.link_mismatches_);
        o.set_warnings(r.warnings_);
        for (auto& i : r.issues_)
        {
            auto* out = o.add_issues();
            out->set_code(i.code_);
            out->set_path(i.path_);
            out->set_severity(i.severity_);
        }
    }
    auto decode(const pb::IntegrityReport& o) -> ig::Report
    {
        ig::Report r;
        r.source_entries_ = o.source_entries();
        r.destination_entries_ = o.destination_entries();
        r.candidate_files_ = o.candidate_files();
        r.compared_files_ = o.compared_files();
        r.source_hashed_bytes_ = o.source_hashed_bytes();
        r.destination_hashed_bytes_ = o.destination_hashed_bytes();
        r.differences_ = o.differences();
        r.errors_ = o.errors();
        r.source_files_ = o.source_files();
        r.destination_files_ = o.destination_files();
        r.source_directories_ = o.source_directories();
        r.destination_directories_ = o.destination_directories();
        r.matched_files_ = o.matched_files();
        r.missing_files_ = o.missing_files();
        r.extra_files_ = o.extra_files();
        r.size_mismatches_ = o.size_mismatches();
        r.type_mismatches_ = o.type_mismatches();
        r.content_mismatches_ = o.content_mismatches();
        r.link_mismatches_ = o.link_mismatches();
        r.warnings_ = o.warnings();
        require(o.version() == 1 && o.algorithm() == "sha256" && o.result() == r.result() &&
                o.complete() == !r.errors_ && o.issues_size() <= ig::max_issues);
        r.actual_ = o.actual_sha256();
        r.truncated_ = o.truncated();
        for (auto& i : o.issues())
            r.issues_.push_back({i.code(), i.path(), i.severity()});
        return r;
    }
    void encode(const ig::Batch& b, pb::IntegrityBatch& o)
    {
        o.set_verification_id(tx::binary(b.id_, 16));
        o.set_manifest_token(tx::binary(b.token_, 16));
        o.set_sequence(b.sequence_);
        o.set_last(b.last_);
        o.set_count(b.count_);
        o.set_error(b.error_);
        for (auto& e : b.entries_)
        {
            auto* m = o.add_entries();
            m->set_index(e.index_);
            m->set_relative_path(e.name_);
            m->set_kind(utils::filesystem::entryKindName(e.kind_));
            m->set_size(e.size_);
            m->set_hard_link_group(e.group_);
            m->set_link_target(e.target_);
        }
        for (auto& d : b.digests_)
        {
            auto* m = o.add_digests();
            m->set_index(d.index_);
            m->set_sha256(d.hash_);
            m->set_error(d.error_);
            m->set_bytes_read(d.read_);
        }
    }
    auto decode(const pb::IntegrityBatch& o) -> ig::Batch
    {
        require(o.ByteSizeLong() <= ig::batch_bytes &&
                o.entries_size() + o.digests_size() <= ig::batch_count);
        ig::Batch b{tx::hex(o.verification_id()), tx::hex(o.manifest_token()), o.sequence()};
        b.last_ = o.last();
        b.count_ = o.count();
        b.error_ = o.error();
        for (auto& e : o.entries())
        {
            require(e.index() < ig::max_entries);
            b.entries_.push_back({static_cast<unsigned>(e.index()), e.relative_path(),
                                  utils::filesystem::parseEntryKind(e.kind()), e.size(),
                                  e.hard_link_group(), e.link_target()});
        }
        for (auto& d : o.digests())
        {
            require(d.index() < ig::max_entries);
            b.digests_.push_back(
                {static_cast<unsigned>(d.index()), d.sha256(), d.error(), d.bytes_read()});
        }
        return b;
    }
    void encode(const ig::Request& q, const ig::Partner* p, pb::IntegrityRequest& o)
    {
        o.set_source(q.source_);
        o.set_destination(q.destination_);
        o.set_expected_sha256(q.expected_);
        o.set_ignore_extra(q.ignore_extra_);
        o.set_content_only(q.content_only_);
        o.set_report_limit(q.limit_);
        if (!p)
            return;
        auto* a = o.mutable_peer();
        a->set_address(p->host_);
        o.set_peer_username(p->username_);
        o.set_peer_token(p->token_);
        o.set_peer_grpc_port(p->peer_grpc_port_);
        if (p->hello_bytes_)
            a->set_tls_hello_record_bytes(*p->hello_bytes_);
        if (!p->proxy_type_.empty())
        {
            auto* proxy = a->mutable_proxy();
            proxy->set_type(p->proxy_type_);
            proxy->set_host(p->proxy_host_);
            proxy->set_port(p->proxy_port_);
            proxy->set_username(p->proxy_username_);
            proxy->set_password(p->proxy_password_);
        }
    }
    auto parse(const pb::IntegrityRequest& o, ig::Partner& p) -> ig::Request
    {
        ig::Request q{o.source(), o.destination(), o.expected_sha256(), o.ignore_extra(),
                      o.content_only()};
        if (o.has_report_limit())
            q.limit_ = o.report_limit();
        q.validate();
        if (o.has_peer())
        {
            auto& a = o.peer();
            p.host_ = a.address();
            require(!p.host_.empty() && q.expected_.empty());
            p.username_ = o.peer_username();
            p.token_ = o.peer_token();
            p.peer_grpc_port_ = o.peer_grpc_port();
            if (a.has_tls_hello_record_bytes())
                p.hello_bytes_ = a.tls_hello_record_bytes();
            p.proxy_type_ = a.proxy().type();
            p.proxy_host_ = a.proxy().host();
            p.proxy_port_ = a.proxy().port();
            p.proxy_username_ = a.proxy().username();
            p.proxy_password_ = a.proxy().password();
        }
        else
            require(o.peer_username().empty() && o.peer_token().empty() && !o.peer_grpc_port());
        return q;
    }
} // namespace netdisk::service::grpc::integrity_wire
