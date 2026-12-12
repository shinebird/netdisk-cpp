#pragma once
#include "netdisk-cpp/service/http/TransferProxy.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <stop_token>

#include <boost/cobalt/task.hpp>
#include <boost/url/authority_view.hpp>

namespace netdisk::service::http
{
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
