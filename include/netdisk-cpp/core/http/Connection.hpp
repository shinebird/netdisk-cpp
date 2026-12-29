#pragma once
#include <limits>

#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Request.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/Types.hpp"
#include "netdisk-cpp/core/http/message/MultiPart.hpp"

#include <string_view>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>

#include <proxy/v4/proxy.h>

namespace netdisk::core::http
{
    struct TransferBusy
    {
    };
    class Connection
    {
        public:
            class Backend
            {
                public:
                    virtual ~Backend() = default;
                    [[nodiscard]] virtual auto responseStarted() const noexcept -> bool = 0;
                    virtual void interruptStream() = 0;
                    virtual auto streamReply(boost::beast::http::status status, StreamSource source,
                                             std::optional<std::uint64_t> length,
                                             std::string_view mime_type, Config& config,
                                             const boost::beast::http::fields& fields)
                        -> boost::cobalt::task<void> = 0;
                    virtual auto staticBodyReply(boost::beast::http::status status,
                                                 std::string_view msg, std::size_t msg_size,
                                                 std::string_view mime_type, Config& config,
                                                 const boost::beast::http::fields& extra_fields)
                        -> boost::cobalt::task<void> = 0;
            };

            std::int64_t user_id_{std::numeric_limits<std::int64_t>::max()};
            explicit Connection(SSLSocketType& socket) : socket_(&socket) {}
            explicit Connection(Backend& backend) noexcept : backend_(&backend) {}
            Connection(const Connection&) = delete;
            auto operator=(const Connection&) -> Connection& = delete;
            [[nodiscard]] auto responseStarted() const noexcept -> bool
            {
                return backend_ ? backend_->responseStarted() : response_started_;
            }

            auto stringReply(std::string_view msg, Config& config) -> boost::cobalt::task<void>;

            auto fileReply(std::string_view path, Config& config) -> boost::cobalt::task<void>;

            // Called on the connection strand only while a streaming response owns the socket.
            void interruptStream()
            {
                if (backend_)
                {
                    backend_->interruptStream();
                    return;
                }
                boost::system::error_code ignored;
                socket_->lowest_layer().close(ignored);
            }
            auto streamReply(boost::beast::http::status status, StreamSource source,
                             std::optional<std::uint64_t> length, std::string_view mime_type,
                             Config& config, const boost::beast::http::fields& fields = {},
                             bool large_chunked = false) -> boost::cobalt::task<void>;

            auto errorReply(boost::beast::http::status status, std::string_view msg, Config& config)
                -> boost::cobalt::task<void>;

            auto staticBodyReply(boost::beast::http::status status, std::string_view msg,
                                 std::size_t msg_size, std::string_view mime_type, Config& config,
                                 const boost::beast::http::fields& extra_fields = {})
                -> boost::cobalt::task<void>;

            auto staticBodyReplyWithETag(boost::beast::http::status status, std::string_view msg,
                                         std::size_t msg_size, std::string_view mime_type,
                                         std::string_view e_tag, Config& config)
                -> boost::cobalt::task<void>;

            auto optionsReply(Config& config) -> boost::cobalt::task<void>;

            auto redirectReply(std::string_view new_target, Config& config)
                -> boost::cobalt::task<void>;

            auto multiPartReply(boost::beast::http::status status,
                                message::MultipartContext& multipart_context, Config& config,
                                const boost::beast::http::fields& extra_fields = {})
                -> boost::cobalt::task<void>;

            template <typename Req> void setRequest(Req& req)
            {
                request_ = pro::make_proxy_view<proxy::Request>(req);
            }

            void setRequestProxy(Request req);
            auto getRequestProxy() -> Request&;

        private:
            boost::beast::error_code error_code_;
            SSLSocketType* socket_{nullptr};
            Backend* backend_{nullptr};
            Request request_;
            bool response_started_{};
    };
} // namespace netdisk::core::http
