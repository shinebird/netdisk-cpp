#pragma once
#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"

#include <boost/json.hpp>

namespace netdisk::service::http::integrity_wire
{
    namespace ig = integrity;
    namespace json = boost::json;
    auto encode(const ig::Report&) -> json::object;
    auto encode(const ig::Progress&) -> json::object;
    auto encode(const ig::Batch&) -> json::object;
    auto request(const ig::Request&, const ig::Partner*) -> json::object;
    auto parse(const json::object&, ig::Partner&) -> ig::Request;
    auto batch(const json::object&) -> ig::Batch;
    auto progress(const json::object&) -> ig::Progress;
    auto report(const json::object&) -> ig::Report;
} // namespace netdisk::service::http::integrity_wire
