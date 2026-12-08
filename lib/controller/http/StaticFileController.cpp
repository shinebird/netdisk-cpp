#include "netdisk-cpp/controller/http/StaticFileController.hpp"
#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/embed_data/EmbedData.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/utils/Config.h"

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string_view>

#include <boost/url/pct_string_view.hpp>

#include <spdlog/spdlog.h>

namespace netdisk::controller::http
{
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(staticFile)
        {
            co_return co_await internal::defaultHandler<boost::beast::http::dynamic_body, true>(
                parser, stream, buffer);
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(staticFile)
        {
            static const std::string prefix = "/user/";
            boost::urls::pct_string_view original_target(match.at("path"));
            const auto decoded_target = original_target.decode();
            const auto target = prefix + decoded_target;

            std::optional<decltype(data::getEmbedData(target))> resource;
            try
            {
                resource = data::getEmbedData(target);
            }
            catch (const std::out_of_range&)
            {
                // The generated resource map uses at() for lookups.
                [&]() NO_INLINE -> void
                {
                    SPDLOG_LOGGER_INFO(spdlog::get("multi_logger"), "Static resource not found: {}",
                                       target);
                }();
            }
            if (!resource)
            {
                co_return co_await connection.errorReply(boost::beast::http::status::not_found, "",
                                                         config);
            }
            const auto& mime =
                utils::mime_type::getMimeTypes(std::filesystem::path{target}.extension().string());
            const std::string_view body{resource->first};
            co_await connection.staticBodyReplyWithETag(boost::beast::http::status::ok, body,
                                                        body.size(), *mime.begin(),
                                                        resource->second, config);
        }
    } // namespace response
} // namespace netdisk::controller::http
