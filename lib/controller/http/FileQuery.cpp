#include "netdisk-cpp/controller/http/FileQuery.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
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
            if (!field || !field->is_string() || body.as_object().size() != 1)
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         "Expected a path", config);
            co_await service::http::queryFiles(field->as_string(), connection, config, slots.get());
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

    NETDISK_CONTROLLER_RESPONSE(fileInfo) { return query(nullptr, connection, config, extra_data); }
} // namespace netdisk::controller::http::response
