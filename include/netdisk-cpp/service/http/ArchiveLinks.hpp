#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <charconv>
#include <optional>
#include <stdexcept>

#include <boost/json.hpp>

namespace netdisk::service::http::linkwire
{
    namespace json = boost::json;
    using Mode = utils::compression::ArchiveLinks;
    using Stats = utils::compression::ArchiveLinkStats;
    inline void describe(json::object& doc, const std::optional<Stats>& links)
    {
        if (!links)
            return;
        doc["links"] = json::object{
            {      "symbolic",        std::to_string(links->symbolic_)},
            {          "hard",            std::to_string(links->hard_)},
            {"copiedSymbolic", std::to_string(links->copied_symbolic_)},
            {    "copiedHard",     std::to_string(links->copied_hard_)},
            {   "copiedBytes",    std::to_string(links->copied_bytes_)}
        };
    }
    inline auto stats(const json::value& value) -> std::optional<Stats>
    {
        const auto* obj = value.as_object().if_contains("links");
        if (!obj)
            return {};
        auto number = [&](std::string_view key)
        {
            const auto& text = obj->at(key).as_string();
            std::uint64_t n{};
            const auto end = text.data() + text.size();
            const auto [pos, ec] = std::from_chars(text.data(), end, n);
            if (ec != std::errc{} || pos != end)
                throw std::runtime_error("Invalid archive link count");
            return n;
        };
        Stats out{number("symbolic"), number("hard"), number("copiedSymbolic"),
                  number("copiedHard"), number("copiedBytes")};
        if (!out.valid())
            throw std::runtime_error("Invalid archive link receipt");
        return out;
    }
    inline auto capabilities(bool restore) -> json::object
    {
        json::array methods;
        for (auto m : utils::compression::link_methods)
            methods.emplace_back(m);
        return {
            {       "version",                                  1},
            { "createArchive",                               true},
            {"extractArchive",                            restore},
            { "symbolicLinks",                               true},
            {     "hardLinks",                               true},
            {  "copyFallback",                               true},
            {  "maxLinkDepth", utils::compression::max_link_depth},
            {       "methods",                 std::move(methods)}
        };
    }
    inline auto supports(const json::value* caps, bool restore, std::string_view method = {},
                         bool copy = false) -> bool
    {
        if (!caps || !caps->is_object())
            return false;
        const auto& obj = caps->as_object();
        const auto has = [&](std::string_view key)
        {
            auto* v = obj.if_contains(key);
            return v && *v == true;
        };
        if (!obj.contains("version") || obj.at("version") != 1 ||
            !has(restore ? "extractArchive" : "createArchive") || !has("symbolicLinks") ||
            !has("hardLinks") || (copy && !has("copyFallback")))
            return false;
        if (method.empty())
            return true;
        const auto* methods = obj.if_contains("methods");
        if (methods && methods->is_array())
            for (const auto& m : methods->as_array())
                if (m.is_string() && std::string_view(m.as_string()) == method)
                    return true;
        return false;
    }
} // namespace netdisk::service::http::linkwire
