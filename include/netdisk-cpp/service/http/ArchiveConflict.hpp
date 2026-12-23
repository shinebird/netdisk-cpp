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
        return cap && cap->at("version") == 1 && cap->at(key) == true;
    }
    inline void describe(json::object& doc, const std::optional<Stats>& stats,
                         std::string_view key = "skipped")
    {
        if (stats)
            doc[key] = json::object{
                {"files", std::to_string(stats->files_)},
                {"bytes", std::to_string(stats->bytes_)}
            };
    }
    inline auto stats(const json::value& doc, std::string_view key = "skipped")
        -> std::optional<Stats>
    {
        const auto* obj = doc.as_object().if_contains(key);
        if (!obj)
            return {};
        auto read = [](const json::value& value, std::string_view field)
        {
            const auto& text = value.at(field).as_string();
            std::uint64_t n{};
            const auto end = text.data() + text.size();
            const auto [pos, ec] = std::from_chars(text.data(), end, n);
            if (ec != std::errc{} || pos != end)
                throw std::runtime_error("Invalid archive skip count");
            return n;
        };
        Stats result{read(*obj, "files"), read(*obj, "bytes")};
        if (key == "skipped" && (doc.as_object().contains("links") ||
                                 !result.valid(read(doc, "fileCount"), read(doc, "extractedSize"))))
            throw std::runtime_error("Invalid skip receipt");
        return result;
    }
} // namespace netdisk::service::http::skipwire
