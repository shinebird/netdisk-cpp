#pragma once
#include "netdisk-cpp/service/http/TransferProxy.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <stop_token>

#include <boost/beast/http/error.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/url/authority_view.hpp>

namespace netdisk::service::http
{
    // Only for a read-only GET on an idle connection, before any response bytes.
    inline auto idleDisconnect(boost::system::error_code ec) -> bool
    {
        namespace asio = boost::asio;
        return ec == asio::error::connection_reset || ec == asio::error::eof ||
               ec == asio::error::connection_aborted || ec == asio::error::broken_pipe ||
               ec == asio::ssl::error::stream_truncated ||
               ec == boost::beast::http::error::end_of_stream;
    }

    class TransferConnection
    {
            using TLS = utils::ssl::ClientTLS;
            using tcp = boost::asio::ip::tcp;

        public:
            TransferConnection(const boost::cobalt::executor&, TLS&, boost::urls::authority_view,
                               std::stop_token, std::size_t tls_output_size = 0);
            auto connect(bool tls, const TransferProxy& proxy) -> boost::cobalt::task<void>;
            auto stream() -> TLS::Stream& { return *socket_; }

        private:
            boost::urls::authority_view authority_;
            std::shared_ptr<tcp::resolver> resolver_;
            std::shared_ptr<TLS::Stream> socket_;
            std::stop_token stop_;
            std::stop_callback<std::function<void()>> cancel_;
    };
} // namespace netdisk::service::http
