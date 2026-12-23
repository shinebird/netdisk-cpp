#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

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
        auto& issues = o["issues"].emplace_array();
        for (auto& i : r.issues_)
            issues.emplace_back(json::object{
                {"severity", i.severity_},
                {    "code",     i.code_},
                {   "entry",    i.entry_}
            });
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
        for (auto& item : o.at("issues").as_array())
        {
            auto& i = item.as_object();
            r.issues_.push_back({std::string(i.at("severity").as_string()),
                                 std::string(i.at("code").as_string()),
                                 std::string(i.at("entry").as_string())});
        }
        if (std::string_view(o.at("status").as_string()) != r.status() ||
            r.issues_.size() > tx::issue_limit)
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
