#include "netdisk-cpp/controller/http/SockJSController.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/utils/RandomId.hpp"

#include <limits>

#include <boost/json.hpp>

namespace netdisk::controller::http::response
{
    namespace json = boost::json;
    namespace beast = boost::beast;
    NETDISK_CONTROLLER_RESPONSE(sockjsInfo)
    {
        const auto info = json::serialize(json::object{
            {    "websocket",                                                      true},
            {"cookie_needed",                                                     false},
            {      "origins",                                        json::array{"*:*"}},
            {      "entropy", utils::randomId(std::numeric_limits<std::int32_t>::max())},
        });
        beast::http::fields fields;
        fields.set(beast::http::field::cache_control, "no-store");
        co_await connection.staticBodyReply(beast::http::status::ok, info, info.size(),
                                            "application/json;charset=UTF-8", config, fields);
    }
} // namespace netdisk::controller::http::response
