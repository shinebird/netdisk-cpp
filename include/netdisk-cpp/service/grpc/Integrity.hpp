#pragma once
#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

namespace netdisk::service::grpc::integrity_wire
{
    namespace ig = integrity;
    namespace pb = netdisk::transfer::v1;
    void encode(const ig::Report&, pb::IntegrityReport&);
    void encode(const ig::Progress&, pb::IntegrityProgress&);
    void encode(const ig::Batch&, pb::IntegrityBatch&);
    void encode(const ig::Request&, const ig::Partner*, pb::IntegrityRequest&);
    auto parse(const pb::IntegrityRequest&, ig::Partner&) -> ig::Request;
    auto decode(const pb::IntegrityBatch&) -> ig::Batch;
    auto decode(const pb::IntegrityProgress&) -> ig::Progress;
    auto decode(const pb::IntegrityReport&) -> ig::Report;
} // namespace netdisk::service::grpc::integrity_wire
