#include "netdisk-cpp/service/http/Integrity.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <charconv>

namespace netdisk::service::http::integrity_wire
{
    namespace tx = transfer;
    using ig::require;
    namespace
    {
        auto str(const json::object& o, std::string_view key) -> std::string
        {
            return std::string(o.at(key).as_string());
        }
        auto number(const json::object& o, std::string_view key) -> std::uint64_t
        {
            auto& s = o.at(key).as_string();
            std::uint64_t n{};
            auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
            require(ec == std::errc{} && end == s.data() + s.size());
            return n;
        }
        void write(json::object& o, const ig::Counts& r)
        {
            o["sourceEntries"] = std::to_string(r.source_entries_);
            o["destinationEntries"] = std::to_string(r.destination_entries_);
            o["candidateFiles"] = std::to_string(r.candidate_files_);
            o["comparedFiles"] = std::to_string(r.compared_files_);
            o["sourceHashedBytes"] = std::to_string(r.source_hashed_bytes_);
            o["destinationHashedBytes"] = std::to_string(r.destination_hashed_bytes_);
            o["differences"] = std::to_string(r.differences_);
            o["errors"] = std::to_string(r.errors_);
        }
        void read(const json::object& o, ig::Counts& r)
        {
            r.source_entries_ = number(o, "sourceEntries");
            r.destination_entries_ = number(o, "destinationEntries");
            r.candidate_files_ = number(o, "candidateFiles");
            r.compared_files_ = number(o, "comparedFiles");
            r.source_hashed_bytes_ = number(o, "sourceHashedBytes");
            r.destination_hashed_bytes_ = number(o, "destinationHashedBytes");
            r.differences_ = number(o, "differences");
            r.errors_ = number(o, "errors");
        }
    } // namespace
    auto encode(const ig::Progress& r) -> json::object
    {
        json::object o{
            {"verificationId",       r.id_},
            {         "state",    r.state_},
            {         "phase",    r.phase_},
            {        "result",   r.result_},
            {      "sequence", r.sequence_}
        };
        write(o, r);
        return o;
    }
    auto progress(const json::object& o) -> ig::Progress
    {
        ig::Progress r;
        r.id_ = str(o, "verificationId");
        r.state_ = str(o, "state");
        r.phase_ = str(o, "phase");
        r.result_ = str(o, "result");
        r.sequence_ = o.at("sequence").to_number<ig::Count>();
        read(o, r);
        return r;
    }
    auto encode(const ig::Report& r) -> json::object
    {
        json::object o{
            {  "version",            1},
            { "complete",   !r.errors_},
            {   "result",   r.result()},
            {"truncated", r.truncated_},
            {"algorithm",     "sha256"}
        };
        if (!r.actual_.empty())
            o["actualSha256"] = tx::hex(r.actual_);
        write(o, r);
        o["sourceFiles"] = std::to_string(r.source_files_);
        o["destinationFiles"] = std::to_string(r.destination_files_);
        o["sourceDirectories"] = std::to_string(r.source_directories_);
        o["destinationDirectories"] = std::to_string(r.destination_directories_);
        o["matchedFiles"] = std::to_string(r.matched_files_);
        o["missingFiles"] = std::to_string(r.missing_files_);
        o["extraFiles"] = std::to_string(r.extra_files_);
        o["sizeMismatches"] = std::to_string(r.size_mismatches_);
        o["typeMismatches"] = std::to_string(r.type_mismatches_);
        o["contentMismatches"] = std::to_string(r.content_mismatches_);
        o["linkMismatches"] = std::to_string(r.link_mismatches_);
        o["warnings"] = std::to_string(r.warnings_);
        auto& issues = o["issues"].emplace_array();
        for (auto& i : r.issues_)
            issues.push_back(json::object{
                {    "code",     i.code_},
                {    "path",     i.path_},
                {"severity", i.severity_}
            });
        return o;
    }
    auto report(const json::object& o) -> ig::Report
    {
        ig::Report r;
        read(o, r);
        require(o.at("version") == 1 && o.at("algorithm") == "sha256" &&
                o.at("complete").as_bool() == !r.errors_ && str(o, "result") == r.result());
        r.truncated_ = o.at("truncated").as_bool();
        if (o.contains("actualSha256"))
            r.actual_ = tx::binary(str(o, "actualSha256"), 32);
        r.source_files_ = number(o, "sourceFiles");
        r.destination_files_ = number(o, "destinationFiles");
        r.source_directories_ = number(o, "sourceDirectories");
        r.destination_directories_ = number(o, "destinationDirectories");
        r.matched_files_ = number(o, "matchedFiles");
        r.missing_files_ = number(o, "missingFiles");
        r.extra_files_ = number(o, "extraFiles");
        r.size_mismatches_ = number(o, "sizeMismatches");
        r.type_mismatches_ = number(o, "typeMismatches");
        r.content_mismatches_ = number(o, "contentMismatches");
        r.link_mismatches_ = number(o, "linkMismatches");
        r.warnings_ = number(o, "warnings");
        for (auto& v : o.at("issues").as_array())
        {
            auto& i = v.as_object();
            require(r.issues_.size() < ig::max_issues);
            r.issues_.push_back({str(i, "code"), str(i, "path"), str(i, "severity")});
        }
        return r;
    }
    auto encode(const ig::Batch& b) -> json::object
    {
        json::object o{
            {"verificationId",                    b.id_},
            { "manifestToken",                 b.token_},
            {      "sequence",              b.sequence_},
            {          "last",                  b.last_},
            {         "count", std::to_string(b.count_)},
            {         "error",                 b.error_}
        };
        auto& entries = o["entries"].emplace_array();
        for (auto& e : b.entries_)
            entries.push_back(json::object{
                {        "index",                                  e.index_},
                { "relativePath",                                   e.name_},
                {         "kind", utils::filesystem::entryKindName(e.kind_)},
                {         "size",                   std::to_string(e.size_)},
                {"hardLinkGroup",                                  e.group_},
                {   "linkTarget",                                 e.target_}
            });
        auto& digests = o["digests"].emplace_array();
        for (auto& d : b.digests_)
            digests.push_back(json::object{
                {    "index",                d.index_},
                {   "sha256",        tx::hex(d.hash_)},
                {"bytesRead", std::to_string(d.read_)},
                {    "error",                d.error_}
            });
        return o;
    }
    auto batch(const json::object& o) -> ig::Batch
    {
        ig::Batch b{str(o, "verificationId"), str(o, "manifestToken"),
                    o.at("sequence").to_number<unsigned>()};
        b.last_ = o.at("last").as_bool();
        b.count_ = number(o, "count");
        b.error_ = str(o, "error");
        require(o.at("entries").as_array().size() + o.at("digests").as_array().size() <=
                ig::batch_count);
        for (auto& v : o.at("entries").as_array())
        {
            auto& e = v.as_object();
            b.entries_.push_back({e.at("index").to_number<unsigned>(), str(e, "relativePath"),
                                  utils::filesystem::parseEntryKind(str(e, "kind")),
                                  number(e, "size"), e.at("hardLinkGroup").to_number<unsigned>(),
                                  str(e, "linkTarget")});
        }
        for (auto& v : o.at("digests").as_array())
        {
            auto& d = v.as_object();
            auto hash = str(d, "sha256");
            b.digests_.push_back({d.at("index").to_number<unsigned>(),
                                  hash.empty() ? "" : tx::binary(hash, 32), str(d, "error"),
                                  number(d, "bytesRead")});
        }
        return b;
    }
    auto request(const ig::Request& q, const ig::Partner* p) -> json::object
    {
        json::object o{
            {     "source",                              q.source_},
            {"ignoreExtra",                        q.ignore_extra_},
            {  "hardLinks", q.content_only_ ? "content" : "strict"},
            {"reportLimit",                               q.limit_}
        };
        if (q.expected_.empty())
            o["destination"] = q.destination_;
        else
            o["sha256"] = tx::hex(q.expected_);
        if (p)
        {
            json::object peer{
                { "address",           p->host_},
                {"username",       p->username_},
                {   "token",          p->token_},
                {"grpcPort", p->peer_grpc_port_}
            };
            if (p->hello_bytes_)
                peer["tlsHelloRecordBytes"] = *p->hello_bytes_;
            if (!p->proxy_type_.empty())
                peer["proxy"] = json::object{
                    {    "type",     p->proxy_type_},
                    {    "host",     p->proxy_host_},
                    {    "port",     p->proxy_port_},
                    {"username", p->proxy_username_},
                    {"password", p->proxy_password_}
                };
            o["peer"] = std::move(peer);
        }
        return o;
    }
    auto parse(const json::object& o, ig::Partner& p) -> ig::Request
    {
        ig::Request q;
        q.source_ = str(o, "source");
        require(o.contains("destination") != o.contains("sha256"));
        if (o.contains("destination"))
            q.destination_ = str(o, "destination");
        else
            q.expected_ = tx::binary(str(o, "sha256"), 32);
        if (o.contains("hardLinks"))
        {
            auto policy = str(o, "hardLinks");
            require(policy == "strict" || policy == "content");
            q.content_only_ = policy == "content";
        }
        if (o.contains("reportLimit"))
            q.limit_ = o.at("reportLimit").to_number<unsigned>();
        if (o.contains("ignoreExtra"))
            q.ignore_extra_ = o.at("ignoreExtra").as_bool();
        if (o.contains("peer"))
        {
            auto& a = o.at("peer").as_object();
            p.host_ = str(a, "address");
            require(!p.host_.empty() && q.expected_.empty());
            p.username_ = str(a, "username");
            p.token_ = str(a, "token");
            if (a.contains("grpcPort"))
                p.peer_grpc_port_ = a.at("grpcPort").to_number<unsigned>();
            if (a.contains("tlsHelloRecordBytes"))
                p.hello_bytes_ = a.at("tlsHelloRecordBytes").to_number<unsigned>();
            if (a.contains("proxy"))
            {
                auto& b = a.at("proxy").as_object();
                p.proxy_type_ = str(b, "type");
                p.proxy_host_ = str(b, "host");
                p.proxy_port_ = b.at("port").to_number<unsigned>();
                if (b.contains("username"))
                    p.proxy_username_ = str(b, "username");
                if (b.contains("password"))
                    p.proxy_password_ = str(b, "password");
            }
        }
        q.validate();
        return q;
    }
} // namespace netdisk::service::http::integrity_wire
