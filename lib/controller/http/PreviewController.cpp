#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/FileIcon.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <boost/locale/utf.hpp>

namespace netdisk::controller::http
{
    namespace
    {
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
            const auto url = boost::urls::parse_origin_form(connection.getRequestProxy()->target());
            if (!url)
                co_return co_await connection.errorReply(bad_request, "Invalid URL", config);
            const auto params = url->params(boost::urls::encoding_opts{false});
            const auto text = utils::url::decodeBase64(getParam(params, "path"), true);
            if (!text || !validPath(*text))
                co_return co_await connection.errorReply(bad_request, "Invalid path", config);

            auto load = [name = std::u8string(text->begin(), text->end()),
                         large = getParam(params, "largeIcon") == "true"]
            { return service::http::getFileIcon(name, large); };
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
            co_await connection.staticBodyReply(ok, *png, png->size(), "image/png", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
