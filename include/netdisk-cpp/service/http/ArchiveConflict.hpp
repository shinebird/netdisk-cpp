#pragma once

#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"

#include <charconv>
#include <optional>
#include <stdexcept>
#include <string>

#include <boost/json.hpp>

namespace netdisk::service::http::skipwire
{
    namespace json = boost::json;
    using Stats = utils::compression::ArchiveSkipStats;
    inline auto supports(const json::value& doc, std::string_view key = "skipExisting") -> bool
    {
        const auto* cap = doc.as_object().if_contains("archiveConflicts");
        return cap && cap->at("version") == 1 && cap->as_object().contains(key) &&
               cap->at(key) == true;
    }
    inline auto destination(utils::compression::ArchiveConflictPolicy policy) -> std::string_view
    {
        using enum utils::compression::ArchiveConflictPolicy;
        switch (policy)
        {
        case skip:
            return "skipExistingDestination";
        case skip_identical:
            return "skipIdenticalDestination";
        case overwrite_if_different:
            return "overwriteIfDifferentDestination";
        default:
            return "destination";
        }
    }
    inline auto directory(utils::compression::ArchiveConflictPolicy policy) -> std::string_view
    {
        using enum utils::compression::ArchiveConflictPolicy;
        switch (policy)
        {
        case skip:
            return "skipExistingDirectory";
        case skip_identical:
            return "skipIdenticalDirectory";
        case overwrite_if_different:
            return "overwriteIfDifferentDirectory";
        default:
            return "directory";
        }
    }
    inline auto policyOf(const json::object& doc, bool peer)
        -> utils::compression::ArchiveConflictPolicy
    {
        using Policy = utils::compression::ArchiveConflictPolicy;
        auto out = Policy::error;
        unsigned n{};
        for (auto policy :
             {Policy::error, Policy::skip, Policy::skip_identical, Policy::overwrite_if_different})
            if (doc.contains(peer ? destination(policy) : directory(policy)))
            {
                ++n;
                out = policy;
            }
        if (n != 1)
            throw std::invalid_argument("Expected one archive destination");
        return out;
    }
    inline auto counts(std::uint64_t files, std::uint64_t bytes) -> json::object
    {
        return {
            {"files", std::to_string(files)},
            {"bytes", std::to_string(bytes)}
        };
    }
    inline void describe(json::object& doc, const std::optional<Stats>& stats,
                         std::string_view key = "skipped")
    {
        if (!stats)
            return;
        doc[key] = counts(stats->files_, stats->bytes_);
        if (key == "skipped" && comparesExisting(stats->policy_))
        {
            doc["conflictPolicy"] = comparisonName(stats->policy_);
            doc["created"] = counts(stats->created_.files_, stats->created_.bytes_);
            doc["replaced"] = counts(stats->replaced_.files_, stats->replaced_.bytes_);
        }
    }
    inline auto stats(const json::value& doc, std::string_view key = "skipped")
        -> std::optional<Stats>
    {
        const auto* obj = doc.as_object().if_contains(key);
        const bool success = key == "skipped";
        if (!obj)
        {
            if (success &&
                (doc.as_object().contains("conflictPolicy") ||
                 doc.as_object().contains("created") || doc.as_object().contains("replaced")))
                throw std::runtime_error("Missing comparison receipt");
            return {};
        }
        auto read = [](const json::value& value, std::string_view field)
        {
            const auto& text = value.at(field).as_string();
            std::uint64_t n{};
            const auto end = text.data() + text.size();
            const auto [pos, ec] = std::from_chars(text.data(), end, n);
            if (ec != std::errc{} || pos != end || (text.size() > 1 && text.front() == '0'))
                throw std::runtime_error("Invalid archive skip count");
            return n;
        };
        Stats result{read(*obj, "files"), read(*obj, "bytes")};
        if (success && doc.as_object().contains("conflictPolicy"))
        {
            result.policy_ =
                utils::compression::comparisonPolicy(doc.at("conflictPolicy").as_string());
            auto pair = [&](std::string_view name)
            {
                const auto& v = doc.at(name);
                return utils::compression::ArchiveCounts{read(v, "files"), read(v, "bytes")};
            };
            result.created_ = pair("created");
            result.replaced_ = pair("replaced");
        }
        else if (success &&
                 (doc.as_object().contains("created") || doc.as_object().contains("replaced")))
            throw std::runtime_error("Unexpected comparison counts");
        if (success && (doc.as_object().contains("links") ||
                        !result.valid(read(doc, "fileCount"), read(doc, "extractedSize"))))
            throw std::runtime_error("Invalid skip receipt");
        return result;
    }
} // namespace netdisk::service::http::skipwire
