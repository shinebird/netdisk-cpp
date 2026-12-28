#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <charconv>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/beast/http/status.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::controller::http::detail
{
    inline auto utf8Path(std::string_view text) -> std::filesystem::path
    {
        return std::u8string(text.begin(), text.end());
    }

    inline auto queryParam(const boost::urls::params_view& params, std::string_view key)
        -> std::string
    {
        if (const auto it = params.find(key); it != params.end())
            return (*it).value;
        return {};
    }

    inline auto parseBatchPaths(std::string_view text)
        -> std::optional<std::vector<std::filesystem::path>>
    {
        boost::system::error_code error;
        const auto json = boost::json::parse(text, error);
        const auto* paths = json.if_array();
        if (error || paths == nullptr)
            return {};
        std::vector<std::filesystem::path> sources;
        sources.reserve(paths->size());
        for (const auto& item : *paths)
        {
            const auto* value = item.if_string();
            if (value == nullptr || value->empty() ||
                value->find('\0') != boost::json::string::npos)
                return {};
            sources.push_back(utf8Path(*value));
        }
        return sources;
    }

    inline auto parseDownload(std::string_view target, bool batch)
        -> std::optional<service::http::DownloadOptions>
    {
        const auto url = boost::urls::parse_origin_form(target);
        if (!url)
            return {};
        const auto encoded_path =
            queryParam(url->params(boost::urls::encoding_opts{false}), "path");
        const auto path = utils::url::decodeBase64(encoded_path, true);
        if (!path || path->empty() || path->contains('\0'))
            return {};
        const auto params = url->params();
        service::http::DownloadOptions options;
        try
        {
            if (batch)
            {
                auto paths = parseBatchPaths(*path);
                if (!paths)
                    return {};
                options.source_ = std::move(*paths);
            }
            else
            {
                options.source_ = utf8Path(*path);
            }
        }
        catch (const std::filesystem::filesystem_error&)
        {
            return {};
        }
        options.alias_ = queryParam(params, "alias");
        if (!batch && queryParam(params, "useZip") != "true")
            return options;
        const auto method = queryParam(params, "compressMethod");
        const auto codec = queryParam(params, "codec");
        options.profile_ = utils::compression::findProfile(method.empty() ? "zip" : method, codec);
        if ((options.profile_ == nullptr) && codec.empty())
            options.profile_ = utils::compression::findProfile("zip", "");
        if (options.profile_ == nullptr)
            return {};
        options.level_ = options.profile_->default_level_;
        const auto level = queryParam(params, "level");
        if (!level.empty())
        {
            const auto [end, error] =
                std::from_chars(level.data(), level.data() + level.size(), options.level_);
            if (error != std::errc{} || end != level.data() + level.size())
                return {};
            if (method == "bzip2" && options.level_ == 0)
                options.level_ = 1;
            if (options.level_ < options.profile_->min_level_ ||
                options.level_ > options.profile_->max_level_)
                return {};
        }
        return options;
    }

    inline auto parseArchive(const boost::json::value& body)
        -> std::expected<service::transfer::ArchiveRequest, boost::beast::http::status>
    {
        namespace wire = boost::beast::http;
        namespace tx = service::transfer;
        const auto* object = body.if_object();
        if (!object)
            return std::unexpected(wire::status::bad_request);
        const auto* paths = object->if_contains("paths");
        tx::ArchiveRequest request;
        if (const auto* tree = object->if_contains("tree"))
        {
            if (paths || !tree->is_object() || tree->as_object().size() != 2)
                return std::unexpected(wire::status::bad_request);
            const auto* base = tree->as_object().if_contains("basePath");
            if (!base || !base->is_string())
                return std::unexpected(wire::status::bad_request);
            request.base_path_.emplace(base->as_string());
            paths = tree->as_object().if_contains("paths");
        }
        if (!paths || !paths->is_array())
            return std::unexpected(wire::status::bad_request);
        if (request.base_path_ && paths->as_array().size() > tx::archive_tree_selections)
            return std::unexpected(wire::status::payload_too_large);
        for (const auto& path : paths->as_array())
        {
            if (!path.is_string())
                return std::unexpected(wire::status::bad_request);
            request.paths_.emplace_back(path.as_string());
        }
        for (const auto& [key, value] : *object)
        {
            if (key == "paths" || key == "tree")
                continue;
            if (key == "preserveLinks" && value == true)
            {
                request.links_ = utils::compression::ArchiveLinks::strict;
                continue;
            }
            if (key == "method" && value.is_string())
                request.method_ = value.as_string();
            else if (key == "codec" && value.is_string())
                request.codec_ = value.as_string();
            else if (key == "level" && value.is_int64() && std::in_range<int>(value.as_int64()))
                request.level_ = static_cast<int>(value.as_int64());
            else
                return std::unexpected(wire::status::bad_request);
        }
        return request;
    }
} // namespace netdisk::controller::http::detail
