#include "netdisk-cpp/controller/http/FileQuery.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/service/http/FileQuery.hpp"

#include <memory>
#include <semaphore>

#include <boost/json.hpp>

namespace netdisk::controller::http::response
{
    namespace
    {
        using Slots = std::counting_semaphore<32>;

        auto query(std::shared_ptr<Slots> slots, core::http::Connection& connection,
                   core::http::Config& config, const std::any& extra) -> boost::cobalt::task<void>
        {
            const auto& body = std::any_cast<const boost::json::value&>(extra);
            const auto* field = body.is_object() ? body.as_object().if_contains("path") : nullptr;
            const auto* inspect = field ? body.as_object().if_contains("inspectLinks") : nullptr;
            const auto* compare = field ? body.as_object().if_contains("sameFileAs") : nullptr;
            if (!field || !field->is_string() || (inspect && !inspect->is_bool()) ||
                (compare && (slots || !compare->is_string())) ||
                body.as_object().size() != 1U + (inspect != nullptr) + (compare != nullptr))
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         "Expected a path", config);
            service::files::QueryOptions options;
            options.inspect_links_ = inspect && inspect->as_bool();
            if (compare)
                options.same_file_as_ = std::string(compare->as_string());
            co_await service::http::queryFiles(field->as_string(), connection, config, slots.get(),
                                               options);
        }
    } // namespace

    auto fileListing() -> core::http::ResponseHandler
    {
        // Each HTTP server owns its own cursor budget.
        return [slots = std::make_shared<Slots>(32)](
                   core::http::Connection& connection, const boost::urls::matches&,
                   core::http::Config& config, std::uint64_t, std::any& extra)
        { return query(slots, connection, config, extra); };
    }

    namespace
    {
        auto searchOptions(const boost::json::value& value)
            -> std::optional<service::files::SearchOptions>
        {
            using namespace service::files;
            SearchOptions options;
            if (!value.is_object())
                return {};
            for (const auto& [key, item] : value.as_object())
            {
                if (key == "path" && item.is_string())
                    options.path_ = item.as_string();
                else if (key == "name" && item.is_string())
                    options.name_ = item.as_string();
                else if (key == "recursive" && item.is_bool())
                    options.recursive_ = item.as_bool();
                else if (key == "inspectLinks" && item.is_bool())
                    options.inspect_links_ = item.as_bool();
                else if (key == "caseSensitive" && item.is_bool())
                    options.case_sensitive_ = item.as_bool();
                else if (key == "type" && item.is_string())
                {
                    if (item.as_string() == "file")
                        options.type_ = SearchType::file;
                    else if (item.as_string() == "directory")
                        options.type_ = SearchType::directory;
                    else if (item.as_string() == "symlink")
                        options.type_ = SearchType::symlink;
                    else if (item.as_string() == "hardlinked")
                        options.type_ = SearchType::hardlinked;
                    else if (item.as_string() != "all")
                        return {};
                }
                else if (key == "limit" && item.is_int64() && item.as_int64() > 0 &&
                         item.as_int64() <= max_results)
                    options.limit_ = static_cast<std::uint32_t>(item.as_int64());
                else if (key == "maxDepth" && item.is_int64() && item.as_int64() > 0 &&
                         item.as_int64() <= max_depth)
                    options.max_depth_ = static_cast<std::uint32_t>(item.as_int64());
                else
                    return {};
            }
            return options;
        }
    } // namespace

    NETDISK_CONTROLLER_RESPONSE(fileSearch)
    {
        auto options = searchOptions(std::any_cast<const boost::json::value&>(extra_data));
        if (!options)
            co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                     "Invalid search parameters", config);
        co_await service::http::searchFiles(std::move(*options), connection, config);
    }

    NETDISK_CONTROLLER_RESPONSE(fileInfo) { return query(nullptr, connection, config, extra_data); }
} // namespace netdisk::controller::http::response
