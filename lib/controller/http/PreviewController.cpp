#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/FileIcon.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <filesystem>
#include <optional>

#include <boost/json.hpp>

#include <boost/locale/utf.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        struct IconRequest
        {
                std::string path_;
                bool large_{};
        };
        auto parseIcon(const boost::json::value& json) -> std::optional<IconRequest>
        {
            const auto* obj = json.if_object();
            if (!obj)
                return {};
            const auto* path = obj->if_contains("path");
            const auto* large = obj->if_contains("largeIcon");
            if (!path || !path->is_string() || (large && !large->is_bool()) ||
                obj->size() != (large ? 2 : 1))
                return {};
            return IconRequest{std::string(path->as_string()), large && large->as_bool()};
        }

        auto validPath(std::string_view text) -> bool
        {
            using namespace boost::locale::utf;
            auto current = text.begin();
            while (current != text.end())
            {
                const auto point = utf_traits<char>::decode(current, text.end());
                if (point == 0 || !is_valid_codepoint(point))
                    return false;
            }
            return !text.empty();
        }
    } // namespace
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(fileIcon)
        {
            co_return co_await internal::defaultHandler<boost::beast::http::dynamic_body, true>(
                parser, stream, buffer);
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(fileIcon)
        {
            using enum boost::beast::http::status;
            namespace wire = boost::beast::http;
            auto& request = connection.getRequestProxy();
            const bool post = request->method() == wire::verb::post;
            std::optional<IconRequest> icon;
            if (post)
            {
                if (request->target() == "/service/preview/fileIcon" &&
                    utils::string::iequalsAscii(request->operator[](wire::field::content_type),
                                                "application/json"))
                    icon = parseIcon(std::any_cast<const boost::json::value&>(extra_data));
            }
            else if (const auto url = boost::urls::parse_origin_form(request->target()))
            {
                const auto params = url->params(boost::urls::encoding_opts{false});
                if (auto text = utils::url::decodeBase64(getParam(params, "path"), true))
                    icon = IconRequest{std::move(*text), getParam(params, "largeIcon") == "true"};
            }
            if (!icon || !validPath(icon->path_))
                co_return co_await connection.errorReply(bad_request, "Invalid path", config);
            const std::filesystem::path name(std::u8string(icon->path_.begin(), icon->path_.end()));
            if (post && !name.is_absolute())
                co_return co_await connection.errorReply(bad_request, "Expected an absolute path",
                                                         config);
            auto load = [&]() -> std::expected<std::string, std::error_code>
            {
                std::error_code error;
                const auto resolved = std::filesystem::canonical(name, error);
                if (error)
                    return std::unexpected(error);
                if (utils::filesystem::reservedUploadPath(resolved))
                    return std::unexpected(std::make_error_code(std::errc::permission_denied));
                return service::http::getFileIcon(resolved, icon->large_);
            };
            const auto png = co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                                      std::move(load));
            if (!png)
            {
                const auto ec = png.error();
                if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory)
                    co_return co_await connection.errorReply(not_found, "File not found", config);
                if (ec == std::errc::permission_denied)
                    co_return co_await connection.errorReply(forbidden, "Access denied", config);
                throw std::system_error(ec);
            }
            wire::fields fields;
            if (post)
                fields.set(wire::field::cache_control, "private, no-store");
            co_await connection.staticBodyReply(ok, *png, png->size(), "image/png", config, fields);
        }
    } // namespace response
} // namespace netdisk::controller::http
