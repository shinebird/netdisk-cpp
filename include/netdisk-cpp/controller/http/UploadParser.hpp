#pragma once

#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>

#include <boost/beast/http/error.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/json.hpp>
#include <boost/system/system_error.hpp>

namespace netdisk::controller::http::detail
{
    [[noreturn]] inline void invalidUploadInfo()
    {
        throw boost::system::system_error(boost::beast::http::error::bad_value);
    }

    inline auto decodeUploadPath(std::string encoded, bool restore_plus) -> std::filesystem::path
    {
        if (restore_plus)
            std::ranges::replace(encoded, ' ', '+');
        const auto decoded = utils::url::decodeBase64(encoded, true);
        if (!decoded || decoded->empty() || decoded->contains('\0'))
            invalidUploadInfo();
        try
        {
            return std::u8string(decoded->begin(), decoded->end());
        }
        catch (const std::filesystem::filesystem_error&)
        {
            invalidUploadInfo();
        }
    }

    inline auto decodeUploadPath(const boost::json::value& info, std::string_view key)
        -> std::filesystem::path
    {
        const auto* field = findStringField(info, key);
        if (field == nullptr)
            invalidUploadInfo();
        return decodeUploadPath(std::string(field->data(), field->size()), key == "path");
    }

    inline auto parseUploadInfo(std::string_view raw) -> service::http::UploadOptions
    {
        boost::system::error_code error;
        auto info = boost::json::parse(raw, error);
        if (error)
            invalidUploadInfo();
        auto directory = decodeUploadPath(info, "path");
        const auto name = decodeUploadPath(info, "fileName");
        if (!utils::filesystem::validUploadFileName(name))
            invalidUploadInfo();
#ifdef _WIN32
        if (directory.has_root_name() && directory == directory.root_name())
            directory += L"/";
#endif
        const auto size = info.try_at("size");
        const auto confirmed = info.try_at("confirmed");
        if (!size || !confirmed)
            invalidUploadInfo();
        std::uint64_t bytes{};
        if (const auto* number = size->if_string())
        {
            const auto* end = std::to_address(number->end());
            const auto result = std::from_chars(number->data(), end, bytes);
            if (result.ec != std::errc{} || result.ptr != end)
                invalidUploadInfo();
        }
        else if (size->is_uint64())
        {
            bytes = size->as_uint64();
        }
        else if (size->is_int64() && size->as_int64() >= 0)
        {
            bytes = static_cast<std::uint64_t>(size->as_int64());
        }
        else
        {
            invalidUploadInfo();
        }
        if (bytes > std::numeric_limits<std::int64_t>::max())
            invalidUploadInfo();
        bool replace{};
        if (confirmed->is_bool())
        {
            replace = confirmed->as_bool();
        }
        else if (const auto* value = confirmed->if_string())
        {
            replace = utils::string::iequalsAscii(*value, "true");
            if (!replace && !utils::string::iequalsAscii(*value, "false"))
                invalidUploadInfo();
        }
        else
        {
            invalidUploadInfo();
        }
        return {.target_ = directory / name, .size_ = bytes, .confirmed_ = replace};
    }

    // Shared header validation for POST /service/file/upload/archive.
    // On HTTP/3 (http3 == true), Transfer-Encoding is forbidden (RFC 9114 §4.2),
    // while Trailer: Content-Digest and Content-Type: application/octet-stream remain required.
    template <class Header>
    auto parseArchiveUploadHeader(const Header& req, bool chunked,
                                  service::transfer::TransferTaskService* tasks, std::int64_t owner,
                                  bool http3) -> service::transfer::ArchiveUploadHeader
    {
        namespace tx = service::transfer;
        using Field = boost::beast::http::field;
        auto require = [](bool ok)
        {
            if (!ok)
                throw tx::UploadError(tx::Issue::invalid, "Invalid archive request");
        };
        auto one = [&](boost::beast::string_view key) -> std::string_view
        {
            require(req.count(key) == 1);
            return req[key];
        };
        if (http3)
        {
            require(!req.count(Field::transfer_encoding) && !req.count(Field::content_length) &&
                    !req.count(Field::content_encoding) && !req.count(Field::content_digest) &&
                    utils::string::iequalsAscii(one("Trailer"), "Content-Digest") &&
                    utils::string::iequalsAscii(one("Content-Type"), "application/octet-stream"));
        }
        else
        {
            require(req.version() == 11 && chunked && !req.count(Field::content_length) &&
                    !req.count(Field::content_encoding) && !req.count(Field::content_digest) &&
                    utils::string::iequalsAscii(one("Transfer-Encoding"), "chunked") &&
                    utils::string::iequalsAscii(one("Trailer"), "Content-Digest") &&
                    utils::string::iequalsAscii(one("Content-Type"), "application/octet-stream"));
        }
        if (req.count(Field::expect))
            require(utils::string::iequalsAscii(one("Expect"), "100-continue"));
        tx::ArchiveUploadHeader h;
        using Mode = utils::compression::ArchiveLinks;
        if (req.count("Netdisk-Archive-Links"))
        {
            require(one("Netdisk-Archive-Links") == "1" && !req.count("Netdisk-Archive-Directory"));
            const auto fallback = one("Netdisk-Archive-Link-Fallback");
            require(fallback == "copy" || fallback == "error");
            h.links_ = fallback == "copy" ? Mode::copy : Mode::strict;
        }
        else
            require(!req.count("Netdisk-Archive-Linked-Directory") &&
                    !req.count("Netdisk-Archive-Link-Fallback"));
        constexpr auto existing = "Netdisk-Archive-Skip-Existing-Directory";
        constexpr auto identical = "Netdisk-Archive-Skip-Identical-Directory";
        constexpr auto different = "Netdisk-Archive-Overwrite-If-Different-Directory";
        constexpr auto directory = "Netdisk-Archive-Directory";
        constexpr auto linked = "Netdisk-Archive-Linked-Directory";
        require(req.count(existing) + req.count(identical) + req.count(different) +
                    req.count(directory) + req.count(linked) +
                    req.count("Netdisk-Archive-Incremental") ==
                1);
        using Policy = utils::compression::ArchiveConflictPolicy;
        const char* field = h.links_ == Mode::off ? directory : linked;
        if (req.count(existing))
        {
            field = existing;
            h.conflict_ = Policy::skip;
        }
        if (req.count(identical))
        {
            field = identical;
            h.conflict_ = Policy::skip_identical;
        }
        if (req.count(different))
        {
            field = different;
            h.conflict_ = Policy::overwrite_if_different;
        }
        require(utils::compression::validConflictPolicy(h.conflict_, h.links_));

        if (req.count("Netdisk-Archive-Incremental"))
        {
            require(tasks && h.links_ == Mode::off);
            auto key = service::http::decodeTicket(
                boost::json::parse(one("Netdisk-Archive-Incremental")).as_object());
            h.plan_ = tasks->incremental_.consume(owner, key, false);
            h.directory_ = h.plan_->target_.directory_;
            h.conflict_ = h.plan_->target_.conflict_;
        }
        else
        {
            auto dest = utils::url::decodeBase64(one(field));
            require(dest.has_value());
            h.directory_ = std::move(*dest);
        }
        h.method_ = one("Netdisk-Archive-Method");
        if (req.count("Netdisk-Archive-Codec"))
            h.codec_ = one("Netdisk-Archive-Codec");
        if (req.count("Netdisk-Archive-Level"))
        {
            auto value = one("Netdisk-Archive-Level");
            int level{};
            auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), level);
            require(ec == std::errc{} && end == value.data() + value.size());
            h.level_ = level;
        }
        if (req.count("Netdisk-Archive-Confirmed"))
        {
            auto flag = one("Netdisk-Archive-Confirmed");
            require(flag == "true" || flag == "false");
            require(!skipsExisting(h.conflict_) || flag == "false");
            if (flag == "true")
                h.conflict_ = Policy::overwrite;
        }
        if (req.count("Netdisk-Archive-Receipt-Id"))
            h.receipt_id_ = tx::binary(one("Netdisk-Archive-Receipt-Id"), 16);
        return h;
    }
} // namespace netdisk::controller::http::detail
