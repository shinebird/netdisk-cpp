#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <stdexcept>

namespace netdisk::service::grpc
{
    namespace tx = transfer;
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
        r.remote_unconfirmed_ = o.remote_unconfirmed();
        return r;
    }
    void encodeReport(const transfer::PreflightReport& r,
                      netdisk::transfer::v1::ArchivePreflightReport& o)
    {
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
        for (auto& i : o.issues())
            r.issues_.push_back({i.severity(), i.code(), i.entry()});
        if (o.status() != r.status() || r.issues_.size() > tx::issue_limit)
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
} // namespace netdisk::service::grpc
