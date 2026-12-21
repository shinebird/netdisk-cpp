#include "netdisk-cpp/controller/http/SockJSController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/utils/RandomId.hpp"

#include <limits>

#include <boost/json.hpp>

namespace netdisk::controller::http::response
{
    namespace json = boost::json;
    namespace beast = boost::beast;
    NETDISK_CONTROLLER_RESPONSE(websocketTicket)
    {
        auto ticket = security::issueWebsocketTicket(config, connection);
        if (ticket.empty())
            co_return co_await connection.errorReply(beast::http::status::unauthorized,
                                                     "Login expired", config);
        beast::http::fields fields;
        fields.set(beast::http::field::set_cookie,
                   "netdisk_ws=" + ticket +
                       "; Secure; HttpOnly; SameSite=Strict; Path=/webSocket/; Max-Age=60");
        fields.set(beast::http::field::cache_control, "no-store");
        co_await connection.staticBodyReply(beast::http::status::ok, "{}", 2, "application/json",
                                            config, fields);
    }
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
