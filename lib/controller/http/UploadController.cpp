#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/data/User.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <algorithm>
#include <charconv>
#include <limits>

#include <boost/beast/core/string.hpp>
#include <boost/json.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        namespace http = boost::beast::http;
        namespace fs = std::filesystem;

        [[noreturn]] void invalidInfo()
        {
            throw boost::system::system_error(http::error::bad_value);
        }

        auto decodePath(std::string encoded, bool restore_plus) -> fs::path
        {
            if (restore_plus)
            {
                std::ranges::replace(encoded, ' ', '+');
            }
            const auto decoded = utils::url::decodeBase64(encoded, true);
            if (!decoded || decoded->empty() || decoded->contains('\0'))
            {
                invalidInfo();
            }
            try
            {
                return std::u8string(decoded->begin(), decoded->end());
            }
            catch (const fs::filesystem_error&)
            {
                invalidInfo();
            }
        }

        auto decodePath(const boost::json::value& info, std::string_view key) -> fs::path
        {
            const auto* field = findStringField(info, key);
            if (field == nullptr)
            {
                invalidInfo();
            }
            return decodePath(std::string(field->data(), field->size()), key == "path");
        }

        auto validFileName(const fs::path& name) -> bool
        {
            if (name != name.filename() || name == "." || name == "..")
            {
                return false;
            }
#ifdef _WIN32
            const auto& text = name.native();
            if (text.find_first_of(L"<>:\"|?*") != std::wstring::npos || text.back() == L'.' ||
                text.back() == L' ' ||
                std::ranges::any_of(text, [](wchar_t letter) { return letter < L' '; }))
            {
                return false;
            }
            // The Windows device-name rules also apply before an extension.
            auto stem = text.substr(0, text.find(L'.'));
            while (stem.ends_with(L' '))
            {
                stem.pop_back();
            }
            for (auto& letter : stem)
            {
                if (letter >= L'a' && letter <= L'z')
                {
                    letter -= L'a' - L'A';
                }
            }
            if (stem == L"CON" || stem == L"NUL" || stem == L"AUX" || stem == L"PRN" ||
                stem == L"CONIN$" || stem == L"CONOUT$")
            {
                return false;
            }
            if (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
                std::wstring_view(L"0123456789\u00b9\u00b2\u00b3").contains(stem.back()))
            {
                return false;
            }
#endif
            return true;
        }

        auto parseUploadInfo(std::string_view raw) -> service::http::UploadOptions
        {
            boost::system::error_code error;
            auto info = boost::json::parse(raw, error);
            if (error)
            {
                invalidInfo();
            }
            auto directory = decodePath(info, "path");
            const auto name = decodePath(info, "fileName");
            if (!validFileName(name))
            {
                invalidInfo();
            }
#ifdef _WIN32
            if (directory.has_root_name() && directory == directory.root_name())
            {
                directory += L"/";
            }
#endif
            const auto size = info.try_at("size");
            const auto confirmed = info.try_at("confirmed");
            if (!size || !confirmed)
            {
                invalidInfo();
            }
            std::uint64_t bytes{};
            if (const auto* number = size->if_string())
            {
                const auto* end = std::to_address(number->end());
                const auto result = std::from_chars(number->data(), end, bytes);
                if (result.ec != std::errc{} || result.ptr != end)
                {
                    invalidInfo();
                }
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
                invalidInfo();
            }
            if (bytes > std::numeric_limits<std::int64_t>::max())
            {
                invalidInfo();
            }
            bool replace{};
            if (confirmed->is_bool())
            {
                replace = confirmed->as_bool();
            }
            else if (const auto* value = confirmed->if_string())
            {
                replace = boost::beast::iequals(*value, "true");
                if (!replace && !boost::beast::iequals(*value, "false"))
                {
                    invalidInfo();
                }
            }
            else
            {
                invalidInfo();
            }
            return {.target_ = directory / name, .size_ = bytes, .confirmed_ = replace};
        }
    } // namespace

    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(batchUploadFiles,
                                   std::shared_ptr<service::http::BatchUploadReceipts> receipts)
        {
            auto destination = decodePath(std::string(parser.get()["targetPath"]), true);
            auto method = std::string(parser.get()["method"]);
            if (utils::compression::findProfile(method, {}) == nullptr)
            {
                invalidInfo();
            }
            auto permit = co_await config.workers().acquire(core::work::WorkKind::stream_input);
            http::request_parser<http::buffer_body> body{std::move(parser)};
            if (!body.is_done() &&
                boost::beast::iequals(body.get()[http::field::expect], "100-continue"))
            {
                http::response<http::empty_body> interim{http::status::continue_,
                                                         body.get().version()};
                co_await http::async_write(stream, interim, boost::cobalt::use_op);
            }
            utils::compression::FileStarted file_started;
            const auto header = body.get()["remoteId"];
            if (!header.empty())
            {
                service::http::BatchUploadReceipts::Id session_id{};
                const auto* end = std::to_address(header.end());
                const auto result =
                    std::from_chars(std::to_address(header.begin()), end, session_id);
                if (result.ec == std::errc{} && result.ptr == end && session_id > 0)
                {
                    auto view = pro::make_proxy_view<core::http::proxy::Request>(body.get());
                    std::int64_t owner = data::User::invalid_id_;
                    if (security::verifyUserToken(view, config, owner) &&
                        owner != data::User::invalid_id_)
                        file_started = co_await receipts->fileStarted(owner, session_id);
                }
            }
            buffer.reserve(64U * 1024U);
            extra_data = co_await service::http::receiveBatchArchive(
                core::http::fromHttpBody(stream, buffer, body), std::move(destination),
                std::move(method), permit, std::move(file_started),
                {.stop_ = config.workers().stopToken()});
            body.get().body() = {};
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }

        NETDISK_CONTROLLER_REQUEST(upload)
        {
            const auto options = parseUploadInfo(parser.get()["info"]);
            auto [request, stored] = co_await service::http::uploadFile(options, parser, stream,
                                                                        buffer, config.workers());
            extra_data = stored;
            co_return std::move(request);
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(batchUploadFiles)
        {
            const auto status = std::any_cast<http::status>(extra_data);
            if (status != http::status::ok)
            {
                co_return co_await connection.errorReply(status, http::obsolete_reason(status),
                                                         config);
            }
            co_await connection.staticBodyReply(status, "", 0, "application/octet-stream", config);
        }

        NETDISK_CONTROLLER_RESPONSE(upload)
        {
            const std::string_view body = std::any_cast<bool>(extra_data) ? "true" : "false";
            co_await connection.staticBodyReply(boost::beast::http::status::ok, body, body.size(),
                                                "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
