#include "netdisk-cpp/core/http3/Server.hpp"
#include "StreamBuffer.hpp"
#include "UdpTransport.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http3/ByteRingBuffer.hpp"
#include "netdisk-cpp/core/http3/DataSignal.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/Router.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/result.hpp>
#include <boost/cobalt/spawn.hpp>
#include <boost/url/parse.hpp>
#include <boost/url/url.hpp>

#ifndef NGHTTP3_NO_SSIZE_T
    #define NGHTTP3_NO_SSIZE_T
#endif
#include <nghttp3/nghttp3.h>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <spdlog/spdlog.h>

namespace netdisk::core::http3
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace d = detail;

        struct RouteEntry
        {
                Handler handler_;
                RouteOptions options_{};
        };

        constexpr std::size_t max_stream_recv_buffer = 4UZ * 1024UZ * 1024UZ;
        constexpr std::uint64_t h3_internal_error = NGHTTP3_H3_INTERNAL_ERROR;
        constexpr std::uint64_t h3_request_cancelled = NGHTTP3_H3_REQUEST_CANCELLED;

        auto alpnSelectCb(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen,
                          const unsigned char* in, unsigned int inlen, void* /*arg*/) -> int
        {
            static constexpr unsigned char h3_proto[] = {2, 'h', '3'};
            unsigned char* chosen = nullptr;
            unsigned char chosen_len = 0;
            if (::SSL_select_next_proto(&chosen, &chosen_len, h3_proto, sizeof(h3_proto), in,
                                        inlen) == OPENSSL_NPN_NEGOTIATED)
            {
                *out = chosen;
                *outlen = chosen_len;
                return SSL_TLSEXT_ERR_OK;
            }
            return SSL_TLSEXT_ERR_NOACK;
        }

        auto loadCertChain(SSL_CTX* ctx, std::string_view chain_pem) -> bool
        {
            BIO* bio = ::BIO_new_mem_buf(chain_pem.data(), static_cast<int>(chain_pem.size()));
            if (!bio)
                return false;
            X509* leaf = ::PEM_read_bio_X509_AUX(bio, nullptr, nullptr, nullptr);
            if (!leaf)
            {
                ::BIO_free(bio);
                return false;
            }
            const bool leaf_ok = ::SSL_CTX_use_certificate(ctx, leaf) == 1;
            ::X509_free(leaf);
            if (!leaf_ok)
            {
                ::BIO_free(bio);
                return false;
            }
            while (X509* extra = ::PEM_read_bio_X509(bio, nullptr, nullptr, nullptr))
            {
                if (::SSL_CTX_add_extra_chain_cert(ctx, extra) != 1)
                {
                    ::X509_free(extra);
                    ::BIO_free(bio);
                    return false;
                }
            }
            ::BIO_free(bio);
            return true;
        }

        auto loadPrivateKey(SSL_CTX* ctx, std::string_view key_pem) -> bool
        {
            BIO* bio = ::BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size()));
            if (!bio)
                return false;
            EVP_PKEY* pkey = ::PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
            ::BIO_free(bio);
            if (!pkey)
                return false;
            const bool ok = ::SSL_CTX_use_PrivateKey(ctx, pkey) == 1;
            ::EVP_PKEY_free(pkey);
            return ok;
        }

        struct PendingTxDatagram
        {
                std::vector<std::byte> buf_;
                std::size_t off_{0};
                std::size_t seg_{0};
                std::size_t cnt_{0};
                sockaddr_storage remote_addr_{};
                int remote_len_{0};
                bool use_uso_{false};
        };
    } // namespace

    struct ServerConnState;

    namespace
    {
        struct StreamContext
        {
                std::weak_ptr<ServerConnState> conn_;
                std::int64_t sid_{-1};
                Request req_;
                std::size_t body_limit_{Server::default_body_limit};
                bool streaming_request_{false};
                bool headers_done_{false};
                bool body_eof_{false};
                bool request_dispatched_{false};
                bool response_started_{false};
                bool closed_{false};
                bool stream_response_open_{false};
                std::stop_source stop_source_;
                ByteRingBuffer recv_buf_;
                std::uint64_t held_rx_credit_{0};
                DataSignal recv_signal_;
                std::shared_ptr<d::StreamSendRing> send_ring_;
                std::string static_body_;
                std::size_t static_off_{0};
                std::uint64_t acked_bytes_{0};
        };

        struct PendingDispatch
        {
                std::shared_ptr<ServerConnState> conn_;
                std::shared_ptr<StreamContext> stream_;
        };
    } // namespace

    struct ResponseStream::Impl
    {
            std::weak_ptr<Server::Impl> server_;
            std::shared_ptr<ServerConnState> conn_;
            std::shared_ptr<StreamContext> stream_;
    };

    struct Server::Impl : std::enable_shared_from_this<Server::Impl>
    {
            asio::strand<Server::Executor> strand_;
            core::http::Config& config_;
            ServerOptions options_;
            d::UsoMode uso_mode_{d::UsoMode::automatic};
            std::size_t max_udp_payload_{d::default_max_udp_payload};
            std::size_t min_uso_pkts_{32UZ};
            std::size_t max_uso_pkts_{45UZ};

            asio::ip::udp::socket sock_;
            asio::steady_timer timer_;
            asio::steady_timer write_retry_timer_;
            asio::steady_timer drain_timer_;
            sockaddr_storage local_addr_{};
            int local_len_{0};
            std::uint16_t bound_port_{0};
            d::HighResTimerGuard timer_guard_;
            d::UdpSender sender_;

            SSL_CTX* ssl_ctx_{nullptr};
            std::unordered_map<std::string, boost::urls::router<RouteEntry>> routers_;
            AuthorizationHandler auth_handler_;
            std::shared_ptr<spdlog::logger> logger_;
            utils::log::ExceptionReporter exceptions_;
            std::function<void(std::exception_ptr)> on_error_;

            std::vector<std::shared_ptr<ServerConnState>> conns_;
            std::unordered_map<d::CidKey, ServerConnState*, d::CidKeyHash> cid_map_;
            ServerConnState* last_conn_{nullptr};
            std::vector<PendingDispatch> pending_dispatch_;
            std::vector<DataCompletion> deferred_wakes_;
            std::vector<PendingTxDatagram> pending_tx_;
            std::array<std::byte, d::max_udp_datagram> rx_buf_{};
            std::array<std::byte, d::uso_max_datagram> tx_buf_{};
            ngtcp2_tstamp current_rx_ts_{0};

            mutable std::mutex stats_mu_;
            ConnectionStats retired_stats_{};
            ConnectionStats active_stats_{};

            std::atomic_uint64_t next_conn_id_{1};
            std::atomic_bool draining_{false};
            bool write_wakeup_posted_{false};
            bool write_retry_armed_{false};
            bool loop_running_{false};
            bool read_waiting_{false};
            bool timer_armed_{false};
            bool drain_timer_armed_{false};
            std::size_t active_handlers_{0};
            std::optional<std::function<void()>> drain_done_;

            Impl(Server::Executor executor, core::http::Config& config, ServerOptions options)
                : strand_(asio::make_strand(executor)), config_(config),
                  options_(std::move(options)), uso_mode_(d::parseUsoMode(options_.uso_mode_)),
                  max_udp_payload_(
                      std::clamp(options_.max_udp_payload_, 1200UZ, d::max_allowed_udp_payload)),
                  sock_(strand_), timer_(strand_), write_retry_timer_(strand_),
                  drain_timer_(strand_)
            {
                if (max_udp_payload_ > d::default_max_udp_payload)
                {
                    const std::size_t per_batch =
                        std::max<std::size_t>(1UZ, d::uso_max_datagram / max_udp_payload_);
                    min_uso_pkts_ = std::max<std::size_t>(2UZ, per_batch);
                    max_uso_pkts_ = std::max<std::size_t>(2UZ, per_batch);
                }
                ::ngtcp2_crypto_ossl_init();
            }

            ~Impl()
            {
                if (ssl_ctx_)
                {
                    ::SSL_CTX_free(ssl_ctx_);
                    ssl_ctx_ = nullptr;
                }
            }

            auto matchRoute(std::string_view method, std::string_view target)
                -> std::optional<RouteOptions>
            {
                const auto it = routers_.find(utils::string::toUpperAscii(method));
                if (it == routers_.end())
                    return std::nullopt;
                auto url = boost::urls::parse_relative_ref(target);
                if (!url)
                    return std::nullopt;
                boost::urls::url stripped(*url);
                boost::urls::matches match;
                if (const auto* route =
                        it->second.find(stripped.remove_query().encoded_segments(), match))
                    return route->options_;
                return std::nullopt;
            }

            void snapshotActiveStats() noexcept;
            void retireConnStats(ServerConnState* conn) noexcept;
            auto schedulePump() -> void;
            void flushWakes() noexcept;
            void removeConn(ServerConnState* conn) noexcept;
            void destroyConnResources(ServerConnState* conn) noexcept;
            void initServerH3(ServerConnState* conn);
            auto drainPendingTx() -> bool;
            void writeEgress(ServerConnState* conn, ngtcp2_tstamp ts);
            auto handleIncoming(const std::byte* data, std::size_t len,
                                const sockaddr_storage& remote, int remote_len, ngtcp2_tstamp ts)
                -> bool;
            void processDispatchQueue();
            void pumpOnce(ngtcp2_tstamp ts);
            void armTimer(ngtcp2_tstamp ts);
            void armRead();
            auto runHandler(std::shared_ptr<ServerConnState> conn,
                            std::shared_ptr<StreamContext> stream) -> cobalt::task<void>;
            auto submitResponseHeaders(ServerConnState* conn, StreamContext* stream,
                                       unsigned status, std::string_view content_type,
                                       std::optional<std::uint64_t> content_length,
                                       const Headers& extra, nghttp3_data_reader* dr) -> bool;
            void resetStream(ServerConnState* conn, std::int64_t sid, std::uint64_t code) noexcept;
            void sendConnectionClose(ServerConnState* conn, ngtcp2_tstamp ts) noexcept;
            void closeAllForDrain() noexcept;
    };

    struct ServerConnState : std::enable_shared_from_this<ServerConnState>
    {
            Server::Impl* server_{nullptr};
            std::uint64_t id_{0};
            sockaddr_storage local_addr_{};
            int local_len_{0};
            sockaddr_storage remote_addr_{};
            int remote_len_{0};
            ngtcp2_path path_{};
            ngtcp2_crypto_conn_ref ref_{};
            ngtcp2_conn* conn_{nullptr};
            SSL* ssl_{nullptr};
            ngtcp2_crypto_ossl_ctx* ossl_ctx_{nullptr};
            nghttp3_conn* h3_{nullptr};
            std::vector<d::CidKey> scid_keys_;
            std::unordered_map<std::int64_t, std::shared_ptr<StreamContext>> streams_;
            d::UsoState uso_;
            std::uint64_t total_acked_bytes_{0};
            std::uint64_t pending_conn_credit_{0};
            std::int64_t pending_stream_sid_{-1};
            std::uint64_t pending_stream_credit_{0};
            std::unordered_map<std::int64_t, std::uint64_t> pending_stream_credits_;
            bool stats_retired_{false};
            bool need_write_{false};
            bool closed_{false};

            ~ServerConnState()
            {
                if (h3_)
                {
                    ::nghttp3_conn_del(h3_);
                    h3_ = nullptr;
                }
                if (ssl_)
                {
                    SSL_set_app_data(ssl_, nullptr);
                    ::SSL_free(ssl_);
                    ssl_ = nullptr;
                }
                if (conn_)
                {
                    ::ngtcp2_conn_del(conn_);
                    conn_ = nullptr;
                }
                if (ossl_ctx_)
                {
                    ::ngtcp2_crypto_ossl_ctx_del(ossl_ctx_);
                    ossl_ctx_ = nullptr;
                }
            }

            static auto getConn(ngtcp2_crypto_conn_ref* ref) -> ngtcp2_conn*
            {
                return static_cast<ServerConnState*>(ref->user_data)->conn_;
            }

            void addRxCredit(std::int64_t sid, std::uint64_t bytes) noexcept
            {
                if (closed_ || !conn_ || bytes == 0ULL)
                    return;
                pending_conn_credit_ += bytes;
                if (pending_stream_sid_ == sid)
                    pending_stream_credit_ += bytes;
                else if (pending_stream_sid_ == -1)
                {
                    pending_stream_sid_ = sid;
                    pending_stream_credit_ = bytes;
                }
                else
                    pending_stream_credits_[sid] += bytes;
            }

            void flushRxCredits() noexcept
            {
                if (!conn_)
                    return;
                if (pending_stream_sid_ != -1 && pending_stream_credit_ > 0ULL)
                    ::ngtcp2_conn_extend_max_stream_offset(conn_, pending_stream_sid_,
                                                           pending_stream_credit_);
                pending_stream_sid_ = -1;
                pending_stream_credit_ = 0ULL;
                if (!pending_stream_credits_.empty())
                {
                    for (const auto& [sid, credit] : pending_stream_credits_)
                    {
                        if (credit > 0ULL)
                            ::ngtcp2_conn_extend_max_stream_offset(conn_, sid, credit);
                    }
                    pending_stream_credits_.clear();
                }
                if (pending_conn_credit_ > 0ULL)
                {
                    ::ngtcp2_conn_extend_max_offset(conn_, pending_conn_credit_);
                    pending_conn_credit_ = 0ULL;
                }
            }
    };

    void Server::Impl::flushWakes() noexcept
    {
        if (deferred_wakes_.empty())
            return;
        auto local = std::move(deferred_wakes_);
        deferred_wakes_.clear();
        for (auto& h : local)
            h(boost::system::error_code{});
    }

    void Server::Impl::snapshotActiveStats() noexcept
    {
        ConnectionStats active{};
        for (const auto& sc : conns_)
        {
            if (!sc->conn_ || sc->closed_ || sc->stats_retired_)
                continue;
            ngtcp2_conn_info ci{};
            ::ngtcp2_conn_get_conn_info(sc->conn_, &ci);
            active.pkt_sent_ += ci.pkt_sent;
            active.pkt_lost_ += ci.pkt_lost;
            active.uso_trips_ += sc->uso_.trips_;
            active.uso_latched_ = active.uso_latched_ || sc->uso_.latched_;
            active.max_tx_udp_payload_size_ =
                std::max(active.max_tx_udp_payload_size_,
                         ::ngtcp2_conn_get_max_tx_udp_payload_size(sc->conn_));
        }
        std::lock_guard lock(stats_mu_);
        active_stats_ = active;
    }

    void Server::Impl::retireConnStats(ServerConnState* conn) noexcept
    {
        if (!conn || conn->stats_retired_ || !conn->conn_)
            return;
        conn->stats_retired_ = true;
        ngtcp2_conn_info ci{};
        ::ngtcp2_conn_get_conn_info(conn->conn_, &ci);
        const std::size_t max_pkt = ::ngtcp2_conn_get_max_tx_udp_payload_size(conn->conn_);
        std::lock_guard lock(stats_mu_);
        retired_stats_.pkt_sent_ += ci.pkt_sent;
        retired_stats_.pkt_lost_ += ci.pkt_lost;
        retired_stats_.uso_trips_ += conn->uso_.trips_;
        retired_stats_.uso_latched_ = retired_stats_.uso_latched_ || conn->uso_.latched_;
        retired_stats_.max_tx_udp_payload_size_ =
            std::max(retired_stats_.max_tx_udp_payload_size_, max_pkt);
    }

    void Server::Impl::destroyConnResources(ServerConnState* conn) noexcept
    {
        retireConnStats(conn);
        conn->closed_ = true;
        for (auto& [sid, st] : conn->streams_)
        {
            st->closed_ = true;
            st->body_eof_ = true;
            st->held_rx_credit_ = 0ULL;
            st->stop_source_.request_stop();
            st->recv_signal_.notifyDeferred(deferred_wakes_);
            if (st->send_ring_)
                st->send_ring_->markClosed(deferred_wakes_);
        }
        conn->streams_.clear();
        if (conn->h3_)
        {
            ::nghttp3_conn_del(conn->h3_);
            conn->h3_ = nullptr;
        }
        if (conn->ssl_)
        {
            SSL_set_app_data(conn->ssl_, nullptr);
            ::SSL_free(conn->ssl_);
            conn->ssl_ = nullptr;
        }
        if (conn->conn_)
        {
            ::ngtcp2_conn_del(conn->conn_);
            conn->conn_ = nullptr;
        }
        if (conn->ossl_ctx_)
        {
            ::ngtcp2_crypto_ossl_ctx_del(conn->ossl_ctx_);
            conn->ossl_ctx_ = nullptr;
        }
    }

    void Server::Impl::removeConn(ServerConnState* conn) noexcept
    {
        for (const auto& k : conn->scid_keys_)
            cid_map_.erase(k);
        if (last_conn_ == conn)
            last_conn_ = nullptr;
        destroyConnResources(conn);
    }

    void Server::Impl::initServerH3(ServerConnState* sc)
    {
        if (sc->h3_)
            return;
        nghttp3_callbacks cbs{};
        cbs.recv_header = [](nghttp3_conn* /*h3*/, std::int64_t sid, std::int32_t /*token*/,
                             nghttp3_rcbuf* name, nghttp3_rcbuf* val, std::uint8_t /*flags*/,
                             void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            auto& st = c->streams_[sid];
            if (!st)
            {
                st = std::make_shared<StreamContext>();
                st->conn_ = c->weak_from_this();
                st->sid_ = sid;
            }
            const auto nb = ::nghttp3_rcbuf_get_buf(name);
            const auto vb = ::nghttp3_rcbuf_get_buf(val);
            const std::string_view k(reinterpret_cast<const char*>(nb.base), nb.len);
            const std::string_view v(reinterpret_cast<const char*>(vb.base), vb.len);
            if (k == ":method")
                st->req_.method_.assign(v);
            else if (k == ":authority")
                st->req_.authority_.assign(v);
            else if (k == ":path")
                st->req_.target_.assign(v);
            else if (!k.starts_with(':'))
            {
                auto& dst = st->headers_done_ ? st->req_.trailers_ : st->req_.headers_;
                dst.emplace_back(utils::string::toLowerAscii(k), std::string(v));
            }
            return 0;
        };
        cbs.recv_trailer = [](nghttp3_conn* /*h3*/, std::int64_t sid, std::int32_t /*token*/,
                              nghttp3_rcbuf* name, nghttp3_rcbuf* val, std::uint8_t /*flags*/,
                              void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            auto it = c->streams_.find(sid);
            if (it == c->streams_.end())
                return 0;
            const auto nb = ::nghttp3_rcbuf_get_buf(name);
            const auto vb = ::nghttp3_rcbuf_get_buf(val);
            const std::string_view k(reinterpret_cast<const char*>(nb.base), nb.len);
            const std::string_view v(reinterpret_cast<const char*>(vb.base), vb.len);
            if (!k.starts_with(':'))
                it->second->req_.trailers_.emplace_back(utils::string::toLowerAscii(k),
                                                        std::string(v));
            return 0;
        };
        cbs.end_headers = [](nghttp3_conn* /*h3*/, std::int64_t sid, int fin, void* ud,
                             void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            auto it = c->streams_.find(sid);
            if (it == c->streams_.end())
                return 0;
            auto& st = it->second;
            if (st->headers_done_)
                return 0;
            st->headers_done_ = true;
            if (const auto route = c->server_->matchRoute(st->req_.method_, st->req_.target_))
            {
                st->body_limit_ = route->body_limit_;
                st->streaming_request_ = route->streaming_request_;
            }
            else
            {
                st->body_limit_ = 0UZ;
                st->streaming_request_ = false;
            }
            if (fin != 0)
                st->body_eof_ = true;
            if (st->streaming_request_ && !st->request_dispatched_)
            {
                st->request_dispatched_ = true;
                c->server_->pending_dispatch_.push_back(PendingDispatch{c->shared_from_this(), st});
            }
            return 0;
        };
        cbs.recv_data = [](nghttp3_conn* /*h3*/, std::int64_t sid, const std::uint8_t* data,
                           std::size_t datalen, void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            auto it = c->streams_.find(sid);
            if (it == c->streams_.end())
            {
                c->addRxCredit(sid, datalen);
                return 0;
            }
            auto& st = it->second;
            if (st->streaming_request_)
            {
                if (st->req_.body_too_large_ ||
                    (st->body_limit_ != 0UZ &&
                     st->req_.body_.size() + st->recv_buf_.size() + datalen > st->body_limit_))
                {
                    st->req_.body_too_large_ = true;
                    c->addRxCredit(sid, datalen + std::exchange(st->held_rx_credit_, 0ULL));
                    st->recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
                    return 0;
                }
                if (datalen > 0UZ)
                    st->recv_buf_.append(reinterpret_cast<const std::byte*>(data), datalen);
                if (st->recv_buf_.size() <= max_stream_recv_buffer)
                    c->addRxCredit(sid, datalen);
                else
                    st->held_rx_credit_ += datalen;
                st->recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
                return 0;
            }
            c->addRxCredit(sid, datalen);
            if (st->req_.body_too_large_)
                return 0;
            if (st->req_.body_.size() + datalen > st->body_limit_)
            {
                st->req_.body_too_large_ = true;
                st->req_.body_.clear();
                return 0;
            }
            st->req_.body_.append(reinterpret_cast<const char*>(data), datalen);
            return 0;
        };
        cbs.deferred_consume = [](nghttp3_conn* /*h3*/, std::int64_t sid, std::size_t consumed,
                                  void* ud, void* /*sud*/) -> int
        {
            static_cast<ServerConnState*>(ud)->addRxCredit(sid, consumed);
            return 0;
        };
        cbs.end_stream = [](nghttp3_conn* /*h3*/, std::int64_t sid, void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            auto it = c->streams_.find(sid);
            if (it == c->streams_.end())
                return 0;
            auto& st = it->second;
            st->body_eof_ = true;
            st->recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
            if (!st->request_dispatched_)
            {
                st->request_dispatched_ = true;
                c->server_->pending_dispatch_.push_back(PendingDispatch{c->shared_from_this(), st});
            }
            return 0;
        };
        cbs.acked_stream_data = [](nghttp3_conn* /*h3*/, std::int64_t sid, std::uint64_t datalen,
                                   void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            c->total_acked_bytes_ += datalen;
            auto it = c->streams_.find(sid);
            if (it != c->streams_.end())
            {
                it->second->acked_bytes_ += datalen;
                if (it->second->send_ring_)
                    it->second->send_ring_->acknowledge(static_cast<std::size_t>(datalen),
                                                        c->server_->deferred_wakes_);
            }
            c->need_write_ = true;
            return 0;
        };
        cbs.stream_close = [](nghttp3_conn* /*h3*/, std::int64_t sid, std::uint64_t /*code*/,
                              void* ud, void* /*sud*/) -> int
        {
            auto* c = static_cast<ServerConnState*>(ud);
            if (auto it = c->streams_.find(sid); it != c->streams_.end())
            {
                if (it->second->held_rx_credit_ > 0ULL)
                {
                    c->pending_conn_credit_ += it->second->held_rx_credit_;
                    it->second->held_rx_credit_ = 0ULL;
                }
                it->second->closed_ = true;
                it->second->body_eof_ = true;
                it->second->stop_source_.request_stop();
                it->second->recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
                if (it->second->send_ring_)
                    it->second->send_ring_->markClosed(c->server_->deferred_wakes_);
                c->streams_.erase(it);
            }
            return 0;
        };

        nghttp3_settings st{};
        ::nghttp3_settings_default(&st);
        if (::nghttp3_conn_server_new(&sc->h3_, &cbs, &st, nullptr, sc) != 0)
            return;
        ::nghttp3_conn_set_max_client_streams_bidi(sc->h3_, options_.max_request_streams_);
        std::int64_t ctrl_id = -1;
        std::int64_t qenc_id = -1;
        std::int64_t qdec_id = -1;
        if (::ngtcp2_conn_open_uni_stream(sc->conn_, &ctrl_id, nullptr) == 0)
            ::nghttp3_conn_bind_control_stream(sc->h3_, ctrl_id);
        if (::ngtcp2_conn_open_uni_stream(sc->conn_, &qenc_id, nullptr) == 0 &&
            ::ngtcp2_conn_open_uni_stream(sc->conn_, &qdec_id, nullptr) == 0)
            ::nghttp3_conn_bind_qpack_streams(sc->h3_, qenc_id, qdec_id);
    }

    auto Server::Impl::drainPendingTx() -> bool
    {
        while (!pending_tx_.empty())
        {
            auto& item = pending_tx_.front();
            std::size_t sent_off = 0UZ;
            const auto rc =
                sender_.sendBatch(sock_, reinterpret_cast<const sockaddr*>(&item.remote_addr_),
                                  item.remote_len_, item.buf_.data() + item.off_,
                                  item.buf_.size() - item.off_, item.seg_, item.use_uso_, sent_off);
            if (rc == d::SendResult::would_block)
            {
                item.off_ += sent_off;
                if (!write_retry_armed_)
                {
                    write_retry_armed_ = true;
                    write_retry_timer_.expires_after(std::chrono::milliseconds(1));
                    write_retry_timer_.async_wait(
                        [self = shared_from_this()](boost::system::error_code ec)
                        {
                            self->write_retry_armed_ = false;
                            if (!ec)
                                self->pumpOnce(d::nowNs());
                        });
                }
                return false;
            }
            pending_tx_.erase(pending_tx_.begin());
        }
        return true;
    }

    void Server::Impl::writeEgress(ServerConnState* sc, ngtcp2_tstamp ts)
    {
        if (!sc->conn_ || sc->closed_)
            return;
        if (!pending_tx_.empty() && !drainPendingTx())
        {
            sc->need_write_ = true;
            return;
        }
        const std::size_t max_pkt = std::min<std::size_t>(
            max_udp_payload_, ::ngtcp2_conn_get_max_tx_udp_payload_size(sc->conn_));
        ngtcp2_conn_info ci{};
        ::ngtcp2_conn_get_conn_info(sc->conn_, &ci);
        if (sender_.usoAvailable() && !sc->uso_.latched_ &&
            sc->total_acked_bytes_ > d::uso_min_acked_bytes)
        {
            sc->uso_.observe(ci.pkt_lost, static_cast<std::size_t>(ci.cwnd), options_.uso_latch_);
        }

        const std::size_t quantum =
            std::max<std::size_t>(max_pkt, ::ngtcp2_conn_get_send_quantum(sc->conn_));
        const std::size_t burst_cap = d::computePacingBurstCap(ci, quantum);
        const bool can_stream =
            sc->h3_ != nullptr && ::ngtcp2_conn_get_max_data_left(sc->conn_) > 0;
        const std::size_t batch_limit = std::min<std::size_t>(d::uso_max_datagram, tx_buf_.size());
        const std::size_t eff_max_uso =
            std::min<std::size_t>(max_uso_pkts_, batch_limit / std::max<std::size_t>(1UZ, max_pkt));

        std::size_t total_sent = 0UZ;
        std::size_t batch_off = 0UZ;
        std::size_t batch_seg = 0UZ;
        std::size_t batch_cnt = 0UZ;
        bool sent_any = false;
        bool blocked = false;
        bool socket_blocked = false;

        auto flush = [&]() -> bool
        {
            if (batch_off == 0UZ)
                return true;
            const bool use_uso = sc->uso_.canUse(sender_.usoAvailable(), batch_cnt, min_uso_pkts_,
                                                 eff_max_uso, batch_off, sc->total_acked_bytes_);
            std::size_t sent_off = 0UZ;
            const auto rc = sender_.sendBatch(
                sock_, reinterpret_cast<const sockaddr*>(&sc->remote_addr_), sc->remote_len_,
                tx_buf_.data(), batch_off, batch_seg, use_uso, sent_off);
            if (rc == d::SendResult::would_block)
            {
                PendingTxDatagram rem;
                rem.buf_.assign(tx_buf_.data() + sent_off, tx_buf_.data() + batch_off);
                rem.seg_ = batch_seg;
                rem.cnt_ = batch_cnt;
                rem.remote_addr_ = sc->remote_addr_;
                rem.remote_len_ = sc->remote_len_;
                rem.use_uso_ = use_uso && sent_off == 0UZ;
                pending_tx_.push_back(std::move(rem));
                if (!write_retry_armed_)
                {
                    write_retry_armed_ = true;
                    write_retry_timer_.expires_after(std::chrono::milliseconds(1));
                    write_retry_timer_.async_wait(
                        [self = shared_from_this()](boost::system::error_code ec)
                        {
                            self->write_retry_armed_ = false;
                            if (!ec)
                                self->pumpOnce(d::nowNs());
                        });
                }
                socket_blocked = true;
                batch_off = 0UZ;
                batch_seg = 0UZ;
                batch_cnt = 0UZ;
                sent_any = true;
                return false;
            }
            batch_off = 0UZ;
            batch_seg = 0UZ;
            batch_cnt = 0UZ;
            sent_any = true;
            return true;
        };

        while (total_sent < burst_cap && !blocked && !socket_blocked)
        {
            if (batch_off + max_pkt > batch_limit ||
                batch_cnt >= std::max<std::size_t>(1UZ, eff_max_uso))
            {
                if (!flush())
                    break;
            }

            std::array<nghttp3_vec, 16> vecs{};
            std::int64_t sid = -1;
            int fin = 0;
            nghttp3_ssize vc = 0;
            for (;;)
            {
                vc = 0;
                sid = -1;
                fin = 0;
                if (can_stream)
                {
                    vc =
                        ::nghttp3_conn_writev_stream(sc->h3_, &sid, &fin, vecs.data(), vecs.size());
                    if (vc < 0)
                    {
                        blocked = true;
                        break;
                    }
                }
                const std::uint32_t flags =
                    NGTCP2_WRITE_STREAM_FLAG_MORE | (fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0U);
                ngtcp2_ssize nd = -1;
                const auto n = ::ngtcp2_conn_writev_stream(
                    sc->conn_, &sc->path_, nullptr,
                    reinterpret_cast<std::uint8_t*>(tx_buf_.data() + batch_off), max_pkt, &nd,
                    flags, sid, reinterpret_cast<const ngtcp2_vec*>(vecs.data()),
                    static_cast<std::size_t>(vc), ts);
                if (n == 0)
                {
                    blocked = true;
                    break;
                }
                if (n < 0)
                {
                    if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED)
                    {
                        ::nghttp3_conn_block_stream(sc->h3_, sid);
                        continue;
                    }
                    if (n == NGTCP2_ERR_STREAM_NOT_FOUND || n == NGTCP2_ERR_STREAM_SHUT_WR)
                    {
                        ::nghttp3_conn_shutdown_stream_write(sc->h3_, sid);
                        continue;
                    }
                    if (n == NGTCP2_ERR_WRITE_MORE)
                    {
                        if (nd >= 0 && sc->h3_)
                            ::nghttp3_conn_add_write_offset(sc->h3_, sid,
                                                            static_cast<std::size_t>(nd));
                        continue;
                    }
                    blocked = true;
                    break;
                }
                if (nd >= 0 && sc->h3_)
                    ::nghttp3_conn_add_write_offset(sc->h3_, sid, static_cast<std::size_t>(nd));
                const auto pkt_len = static_cast<std::size_t>(n);
                total_sent += pkt_len;
                if (batch_cnt == 0UZ)
                {
                    batch_seg = pkt_len;
                    batch_off = pkt_len;
                    batch_cnt = 1UZ;
                }
                else if (pkt_len == batch_seg)
                {
                    batch_off += pkt_len;
                    ++batch_cnt;
                }
                else if (pkt_len < batch_seg)
                {
                    batch_off += pkt_len;
                    ++batch_cnt;
                    if (!flush())
                        break;
                }
                else
                {
                    std::array<std::byte, d::max_allowed_udp_payload> saved{};
                    const bool can_save = pkt_len <= saved.size();
                    if (can_save)
                        std::memcpy(saved.data(), tx_buf_.data() + batch_off, pkt_len);
                    if (!flush())
                        break;
                    if (can_save)
                        std::memcpy(tx_buf_.data(), saved.data(), pkt_len);
                    batch_seg = pkt_len;
                    batch_off = pkt_len;
                    batch_cnt = 1UZ;
                }
                break;
            }
        }
        if (!socket_blocked)
            (void)flush();
        if (sent_any)
            ::ngtcp2_conn_update_pkt_tx_time(sc->conn_, ts);
        sc->need_write_ = !blocked;
    }

    auto Server::Impl::handleIncoming(const std::byte* data, std::size_t len,
                                      const sockaddr_storage& remote, int remote_len,
                                      ngtcp2_tstamp ts) -> bool
    {
        if (len == 0UZ)
            return false;
        const auto* udata = reinterpret_cast<const std::uint8_t*>(data);
        ngtcp2_version_cid vc{};
        if (::ngtcp2_pkt_decode_version_cid(&vc, udata, len, NGTCP2_MAX_CIDLEN) != 0)
            return false;
        const d::CidKey dkey = d::makeCidKey(vc.dcid, vc.dcidlen);
        ServerConnState* target = nullptr;
        if (last_conn_ && !last_conn_->closed_)
        {
            for (const auto& k : last_conn_->scid_keys_)
            {
                if (k == dkey)
                {
                    target = last_conn_;
                    break;
                }
            }
        }
        if (!target)
        {
            if (auto it = cid_map_.find(dkey); it != cid_map_.end())
                target = it->second;
        }
        const bool new_connection = !target && !draining_ && (udata[0] & 0x80U) != 0U;
        if (new_connection)
        {
            auto sc = std::make_shared<ServerConnState>();
            sc->server_ = this;
            sc->id_ = next_conn_id_.fetch_add(1, std::memory_order_relaxed);
            sc->local_addr_ = local_addr_;
            sc->local_len_ = local_len_;
            sc->remote_addr_ = remote;
            sc->remote_len_ = remote_len;
            sc->path_.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&sc->local_addr_);
            sc->path_.local.addrlen = sc->local_len_;
            sc->path_.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&sc->remote_addr_);
            sc->path_.remote.addrlen = sc->remote_len_;

            ngtcp2_cid scid{};
            ngtcp2_cid dcid{};
            ngtcp2_cid odcid{};
            scid.datalen = NGTCP2_MAX_CIDLEN;
            ::RAND_bytes(scid.data, static_cast<int>(scid.datalen));
            ::ngtcp2_cid_init(&dcid, vc.scid, vc.scidlen);
            ::ngtcp2_cid_init(&odcid, vc.dcid, vc.dcidlen);

            ngtcp2_settings st{};
            ::ngtcp2_settings_default(&st);
            st.initial_ts = ts;
            st.cc_algo = options_.bbr_ ? NGTCP2_CC_ALGO_BBR : NGTCP2_CC_ALGO_CUBIC;
            st.max_window = d::conn_rx_window;
            st.max_stream_window = 0U;
            st.max_tx_udp_payload_size = max_udp_payload_;
            st.no_pmtud = max_udp_payload_ > d::default_max_udp_payload ? 1 : 0;
            if (max_udp_payload_ > d::default_max_udp_payload)
                st.no_tx_udp_payload_size_shaping = 1;
            st.ack_thresh = d::quic_ack_thresh;
            if (d::isLoopbackSockAddr(remote))
                st.initial_rtt = d::loopback_initial_rtt_ns;

            ngtcp2_transport_params tp{};
            ::ngtcp2_transport_params_default(&tp);
            tp.initial_max_streams_bidi = options_.max_request_streams_;
            tp.initial_max_streams_uni = 3ULL;
            tp.initial_max_stream_data_bidi_remote = d::bidi_stream_rx_window;
            tp.initial_max_stream_data_uni = d::uni_stream_rx_window;
            tp.initial_max_data = d::conn_rx_window;
            tp.max_ack_delay = d::quic_max_ack_delay_ns;
            tp.original_dcid = odcid;
            tp.original_dcid_present = 1;

            ngtcp2_callbacks cbs{};
            cbs.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
            cbs.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
            cbs.encrypt = ngtcp2_crypto_encrypt_cb;
            cbs.decrypt = ngtcp2_crypto_decrypt_cb;
            cbs.hp_mask = ngtcp2_crypto_hp_mask_cb;
            cbs.update_key = ngtcp2_crypto_update_key_cb;
            cbs.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
            cbs.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
            cbs.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
            cbs.rand = [](std::uint8_t* dst, std::size_t n, const ngtcp2_rand_ctx*)
            { ::RAND_bytes(dst, static_cast<int>(n)); };
            cbs.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* id, std::uint8_t* tok,
                                           std::size_t n, void* ud) -> int
            {
                ::RAND_bytes(id->data, static_cast<int>(n));
                ::RAND_bytes(tok, NGTCP2_STATELESS_RESET_TOKENLEN);
                id->datalen = n;
                auto* c = static_cast<ServerConnState*>(ud);
                const auto key = d::makeCidKey(id->data, n);
                c->scid_keys_.push_back(key);
                c->server_->cid_map_.emplace(key, c);
                return 0;
            };
            cbs.recv_rx_key = [](ngtcp2_conn*, ngtcp2_encryption_level lvl, void* ud) -> int
            {
                if (lvl == NGTCP2_ENCRYPTION_LEVEL_1RTT)
                {
                    auto* c = static_cast<ServerConnState*>(ud);
                    c->server_->initServerH3(c);
                }
                return 0;
            };
            cbs.recv_stream_data = [](ngtcp2_conn*, std::uint32_t fl, std::int64_t sid,
                                      std::uint64_t /*off*/, const std::uint8_t* payload,
                                      std::size_t plen, void* ud, void* /*sud*/) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (!c->h3_)
                    return 0;
                const auto n = ::nghttp3_conn_read_stream2(
                    c->h3_, sid, payload, plen, (fl & NGTCP2_STREAM_DATA_FLAG_FIN) ? 1 : 0,
                    c->server_->current_rx_ts_);
                if (n < 0)
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                if (n > 0)
                    c->addRxCredit(sid, static_cast<std::uint64_t>(n));
                return 0;
            };
            cbs.acked_stream_data_offset = [](ngtcp2_conn*, std::int64_t sid, std::uint64_t /*off*/,
                                              std::uint64_t dl, void* ud, void* /*sud*/) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (c->h3_)
                {
                    ::nghttp3_conn_add_ack_offset(c->h3_, sid, dl);
                    c->need_write_ = true;
                }
                return 0;
            };
            cbs.stream_reset = [](ngtcp2_conn*, std::int64_t sid, std::uint64_t, std::uint64_t,
                                  void* ud, void*) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (c->h3_)
                    (void)::nghttp3_conn_shutdown_stream_read(c->h3_, sid);
                if (auto it = c->streams_.find(sid); it != c->streams_.end())
                {
                    auto& st = *it->second;
                    st.stop_source_.request_stop();
                    st.recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
                }
                return 0;
            };
            cbs.recv_stop_sending = [](ngtcp2_conn*, std::int64_t sid, std::uint64_t, void* ud,
                                       void*) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (c->h3_)
                    (void)::nghttp3_conn_shutdown_stream_write(c->h3_, sid);
                if (auto it = c->streams_.find(sid);
                    it != c->streams_.end() && it->second->send_ring_)
                    it->second->send_ring_->markClosed(c->server_->deferred_wakes_);
                return 0;
            };
            cbs.extend_max_remote_streams_bidi = [](ngtcp2_conn*, std::uint64_t limit,
                                                    void* ud) -> int
            {
                if (auto* c = static_cast<ServerConnState*>(ud); c->h3_)
                    ::nghttp3_conn_set_max_client_streams_bidi(c->h3_, limit);
                return 0;
            };
            cbs.stream_close = [](ngtcp2_conn* conn, std::uint32_t, std::int64_t sid,
                                  std::uint64_t code, void* ud, void* /*sud*/) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (c->h3_)
                    ::nghttp3_conn_close_stream(c->h3_, sid, code);
                // MAX_STREAMS is cumulative. Only the QUIC close callback replenishes it.
                if (::ngtcp2_is_bidi_stream(sid) && !::ngtcp2_conn_is_local_stream2(conn, sid))
                {
                    ::ngtcp2_conn_extend_max_streams_bidi(conn, 1UZ);
                    c->need_write_ = true;
                }
                if (auto it = c->streams_.find(sid); it != c->streams_.end())
                {
                    if (it->second->held_rx_credit_ > 0ULL)
                    {
                        c->pending_conn_credit_ += it->second->held_rx_credit_;
                        it->second->held_rx_credit_ = 0ULL;
                    }
                    it->second->closed_ = true;
                    it->second->body_eof_ = true;
                    it->second->stop_source_.request_stop();
                    it->second->recv_signal_.notifyDeferred(c->server_->deferred_wakes_);
                    if (it->second->send_ring_)
                        it->second->send_ring_->markClosed(c->server_->deferred_wakes_);
                    c->streams_.erase(it);
                }
                return 0;
            };
            cbs.extend_max_stream_data = [](ngtcp2_conn*, std::int64_t sid, std::uint64_t, void* ud,
                                            void* /*sud*/) -> int
            {
                auto* c = static_cast<ServerConnState*>(ud);
                if (c->h3_)
                {
                    ::nghttp3_conn_unblock_stream(c->h3_, sid);
                    c->need_write_ = true;
                }
                return 0;
            };

            if (::ngtcp2_conn_server_new(&sc->conn_, &dcid, &scid, &sc->path_, vc.version, &cbs,
                                         &st, &tp, nullptr, sc.get()) != 0)
                return false;
            sc->ref_.get_conn = ServerConnState::getConn;
            sc->ref_.user_data = sc.get();
            sc->ssl_ = ::SSL_new(ssl_ctx_);
            if (!sc->ssl_)
                return false;
            SSL_set_app_data(sc->ssl_, &sc->ref_);
            ::SSL_set_accept_state(sc->ssl_);
            if (::ngtcp2_crypto_ossl_ctx_new(&sc->ossl_ctx_, sc->ssl_) != 0)
                return false;
            ::ngtcp2_conn_set_tls_native_handle(sc->conn_, sc->ossl_ctx_);
            ::ngtcp2_crypto_ossl_configure_server_session(sc->ssl_);
            sc->scid_keys_.push_back(d::makeCidKey(scid.data, scid.datalen));
            sc->scid_keys_.push_back(d::makeCidKey(odcid.data, odcid.datalen));
            for (const auto& k : sc->scid_keys_)
                cid_map_.emplace(k, sc.get());
            target = sc.get();
            conns_.push_back(std::move(sc));
        }
        if (!target || target->closed_)
            return false;
        last_conn_ = target;
        ngtcp2_pkt_info pi{};
        const int read_rc =
            ::ngtcp2_conn_read_pkt(target->conn_, &target->path_, &pi, udata, len, ts);
        if (read_rc != 0)
        {
            ngtcp2_ccerr ccerr{};
            ::ngtcp2_ccerr_set_application_error(&ccerr, NGHTTP3_H3_MESSAGE_ERROR, nullptr, 0);
            std::array<std::uint8_t, 1280> buf{};
            ngtcp2_path_storage ps{};
            ::ngtcp2_path_storage_zero(&ps);
            const auto cn = ::ngtcp2_conn_write_connection_close(
                target->conn_, &ps.path, nullptr, buf.data(), buf.size(), &ccerr, ts);
            if (cn > 0)
            {
                std::size_t off = 0UZ;
                (void)sender_.sendBatch(
                    sock_, reinterpret_cast<const sockaddr*>(&target->remote_addr_),
                    target->remote_len_, reinterpret_cast<const std::byte*>(buf.data()),
                    static_cast<std::size_t>(cn), static_cast<std::size_t>(cn), false, off);
            }
            target->closed_ = true;
            return false;
        }
        target->need_write_ = true;
        return new_connection;
    }

    auto Server::Impl::submitResponseHeaders(ServerConnState* conn, StreamContext* stream,
                                             unsigned status, std::string_view content_type,
                                             std::optional<std::uint64_t> content_length,
                                             const Headers& extra, nghttp3_data_reader* dr) -> bool
    {
        if (!conn->h3_ || conn->closed_ || stream->closed_)
            return false;
        const std::string status_str = std::to_string(status);
        std::string len_str;
        std::vector<nghttp3_nv> nva;
        nva.reserve(3UZ + extra.size());
        nva.push_back(d::makeNv(":status", status_str));
        if (!content_type.empty())
            nva.push_back(d::makeNv("content-type", content_type));
        if (content_length)
        {
            len_str = std::to_string(*content_length);
            nva.push_back(d::makeNv("content-length", len_str));
        }
        for (const auto& [k, v] : extra)
            nva.push_back(d::makeNv(k, v));
        stream->response_started_ = true;
        const int rv =
            ::nghttp3_conn_submit_response(conn->h3_, stream->sid_, nva.data(), nva.size(), dr);
        if (rv != 0)
            return false;
        conn->need_write_ = true;
        return true;
    }

    void Server::Impl::resetStream(ServerConnState* conn, std::int64_t sid,
                                   std::uint64_t code) noexcept
    {
        if (conn->closed_)
            return;
        if (conn->h3_)
            ::nghttp3_conn_shutdown_stream_write(conn->h3_, sid);
        if (conn->conn_)
            ::ngtcp2_conn_shutdown_stream(conn->conn_, 0, sid, code);
        conn->need_write_ = true;
    }

    void Server::Impl::sendConnectionClose(ServerConnState* conn, ngtcp2_tstamp ts) noexcept
    {
        if (!conn->conn_ || conn->closed_)
            return;
        ngtcp2_ccerr ccerr{};
        ::ngtcp2_ccerr_set_application_error(&ccerr, NGHTTP3_H3_NO_ERROR, nullptr, 0);
        std::array<std::uint8_t, 1280> buf{};
        ngtcp2_path_storage ps{};
        ::ngtcp2_path_storage_zero(&ps);
        const auto n = ::ngtcp2_conn_write_connection_close(conn->conn_, &ps.path, nullptr,
                                                            buf.data(), buf.size(), &ccerr, ts);
        if (n > 0)
        {
            std::size_t off = 0UZ;
            (void)sender_.sendBatch(
                sock_, reinterpret_cast<const sockaddr*>(&conn->remote_addr_), conn->remote_len_,
                reinterpret_cast<const std::byte*>(buf.data()), static_cast<std::size_t>(n),
                static_cast<std::size_t>(n), false, off);
        }
    }

    auto Server::Impl::runHandler(std::shared_ptr<ServerConnState> conn,
                                  std::shared_ptr<StreamContext> stream) -> cobalt::task<void>
    {
        ++active_handlers_;
        struct Guard
        {
                Server::Impl* self_;
                ~Guard()
                {
                    --self_->active_handlers_;
                    if (self_->draining_ && self_->active_handlers_ == 0UZ && self_->drain_done_)
                    {
                        auto done = std::move(*self_->drain_done_);
                        self_->drain_done_.reset();
                        asio::post(self_->strand_, std::move(done));
                    }
                }
        } guard{this};

        auto resp_impl = std::make_shared<ResponseStream::Impl>(
            ResponseStream::Impl{weak_from_this(), conn, stream});
        ResponseStream response(std::move(resp_impl));
        try
        {
            if (draining_)
            {
                response.errorReply(503, "Server draining");
                co_return;
            }
            const auto admitted = config_.workers().admit(strand_);
            (void)admitted;
            if (stream->req_.body_too_large_)
            {
                response.errorReply(413, "Payload Too Large");
                co_return;
            }
            const auto url = boost::urls::parse_relative_ref(stream->req_.target_);
            if (!url)
            {
                response.errorReply(400, "Bad Request");
                co_return;
            }
            if (!auth_handler_ || !auth_handler_(stream->req_, config_, response.user_id_))
            {
                response.errorReply(401, "401 Unauthorized");
                co_return;
            }
            const auto it = routers_.find(utils::string::toUpperAscii(stream->req_.method_));
            if (it == routers_.end())
            {
                response.errorReply(404, "No such page");
                co_return;
            }
            boost::urls::matches match;
            boost::urls::url stripped(*url);
            const auto* route = it->second.find(stripped.remove_query().encoded_segments(), match);
            if (!route)
            {
                response.errorReply(404, "No such page");
                co_return;
            }
            co_await route->handler_(response, stream->req_, match, config_, conn->id_);
        }
        catch (const core::http::TransferBusy&)
        {
            if (!stream->closed_ && !conn->closed_ && !response.responseStarted())
                response.errorReply(429, "Too Many Requests",
                                    {
                                        {"retry-after", "1"}
                });
        }
        catch (const work::WorkException& error)
        {
            if (!stream->closed_ && !conn->closed_ && error.code() != work::WorkError::cancelled)
            {
                if (!response.responseStarted())
                    response.errorReply(503, "Service Unavailable");
                else
                    resetStream(conn.get(), stream->sid_, NGHTTP3_H3_INTERNAL_ERROR);
            }
        }
        catch (...)
        {
            if (!stream->closed_ && !conn->closed_)
            {
                exceptions_.trySubmit(logger_, "HTTP/3 request", std::current_exception());
                if (!response.responseStarted())
                    response.errorReply(500, "Internal Server Error");
                else
                    resetStream(conn.get(), stream->sid_, NGHTTP3_H3_INTERNAL_ERROR);
            }
        }
        schedulePump();
    }

    void Server::Impl::processDispatchQueue()
    {
        if (pending_dispatch_.empty())
            return;
        auto local = std::move(pending_dispatch_);
        pending_dispatch_.clear();
        for (auto& item : local)
        {
            cobalt::spawn(strand_, runHandler(std::move(item.conn_), std::move(item.stream_)),
                          [](std::exception_ptr) noexcept {});
        }
    }

    void Server::Impl::pumpOnce(ngtcp2_tstamp ts)
    {
        if (!sock_.is_open())
            return;
        current_rx_ts_ = ts;
        for (std::size_t burst = 0; burst < d::recv_batch_size; ++burst)
        {
            sockaddr_storage rem{};
            int rlen = sizeof(rem);
            const std::size_t got =
                d::UdpSender::recvFromNonBlocking(sock_, rx_buf_.data(), rx_buf_.size(), rem, rlen);
            if (got == 0UZ)
                break;
            // Give a new connection its first write turn before draining more datagrams.
            // armRead() below covers any packets still queued on the shared socket.
            if (handleIncoming(rx_buf_.data(), got, rem, rlen, ts))
                break;
        }

        flushWakes();
        processDispatchQueue();

        if (!pending_tx_.empty())
            (void)drainPendingTx();

        for (auto it = conns_.begin(); it != conns_.end();)
        {
            auto* c = it->get();
            c->flushRxCredits();
            if (c->closed_ || (c->conn_ && (::ngtcp2_conn_in_draining_period(c->conn_) ||
                                            ::ngtcp2_conn_in_closing_period(c->conn_))))
            {
                removeConn(c);
                it = conns_.erase(it);
                continue;
            }
            if (::ngtcp2_conn_get_expiry(c->conn_) <= ts)
            {
                if (::ngtcp2_conn_handle_expiry(c->conn_, ts) != 0)
                {
                    removeConn(c);
                    it = conns_.erase(it);
                    continue;
                }
                c->need_write_ = true;
            }
            if (c->need_write_)
                writeEgress(c, ts);
            ++it;
        }
        flushWakes();
        processDispatchQueue();
        snapshotActiveStats();
        if (!draining_ || active_handlers_ > 0UZ)
        {
            armTimer(ts);
            armRead();
        }
    }

    auto Server::Impl::schedulePump() -> void
    {
        if (write_wakeup_posted_)
            return;
        write_wakeup_posted_ = true;
        asio::post(strand_,
                   [self = shared_from_this()]
                   {
                       self->write_wakeup_posted_ = false;
                       self->pumpOnce(d::nowNs());
                   });
    }

    void Server::Impl::armTimer(ngtcp2_tstamp ts)
    {
        ngtcp2_tstamp min_exp = UINT64_MAX;
        for (const auto& c : conns_)
        {
            if (c->conn_ && !c->closed_)
                min_exp = std::min(min_exp, ::ngtcp2_conn_get_expiry(c->conn_));
        }
        if (min_exp == UINT64_MAX)
        {
            if (timer_armed_)
            {
                timer_armed_ = false;
                timer_.cancel();
            }
            return;
        }
        const auto wait_ns = min_exp > ts ? (min_exp - ts) : 0ULL;
        const auto wait_dur =
            std::chrono::nanoseconds(std::min<ngtcp2_tstamp>(wait_ns, 50'000'000ULL));
        timer_armed_ = true;
        timer_.expires_after(wait_dur);
        timer_.async_wait(
            [self = shared_from_this()](boost::system::error_code ec)
            {
                self->timer_armed_ = false;
                if (!ec && (!self->draining_ || self->active_handlers_ > 0UZ))
                    self->pumpOnce(d::nowNs());
            });
    }

    void Server::Impl::armRead()
    {
        if (read_waiting_ || (draining_ && active_handlers_ == 0UZ) || !sock_.is_open())
            return;
        read_waiting_ = true;
        sock_.async_wait(asio::ip::udp::socket::wait_read,
                         [self = shared_from_this()](boost::system::error_code ec)
                         {
                             self->read_waiting_ = false;
                             if (!ec && (!self->draining_ || self->active_handlers_ > 0UZ))
                                 self->pumpOnce(d::nowNs());
                         });
    }

    void Server::Impl::closeAllForDrain() noexcept
    {
        const auto ts = d::nowNs();
        drain_done_.reset();
        if (drain_timer_armed_)
        {
            drain_timer_armed_ = false;
            drain_timer_.cancel();
        }
        for (auto& c : conns_)
        {
            sendConnectionClose(c.get(), ts);
            removeConn(c.get());
        }
        conns_.clear();
        snapshotActiveStats();
        pending_tx_.clear();
        flushWakes();
        boost::system::error_code ignored;
        timer_.cancel();
        write_retry_timer_.cancel();
        std::ignore = sock_.close(ignored);
    }

    ResponseStream::ResponseStream(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
    ResponseStream::~ResponseStream() = default;

    auto ResponseStream::stopToken() const noexcept -> std::stop_token
    {
        return impl_->stream_->stop_source_.get_token();
    }

    auto ResponseStream::responseStarted() const noexcept -> bool
    {
        return impl_->stream_->response_started_;
    }

    auto ResponseStream::bodyEof() const noexcept -> bool
    {
        return impl_->stream_->body_eof_ && impl_->stream_->recv_buf_.size() == 0UZ;
    }

    auto ResponseStream::bodyTrailers() const noexcept -> const Headers&
    {
        return impl_->stream_->req_.trailers_;
    }

    auto ResponseStream::sendInterim(unsigned status, const Headers& headers) -> bool
    {
        auto server = impl_->server_.lock();
        if (!server || impl_->conn_->closed_ || impl_->stream_->closed_ || !impl_->conn_->h3_ ||
            impl_->stream_->response_started_)
            return false;
        const std::string status_str = std::to_string(status);
        std::vector<nghttp3_nv> nva;
        nva.reserve(1UZ + headers.size());
        nva.push_back(d::makeNv(":status", status_str));
        for (const auto& [k, v] : headers)
            nva.push_back(d::makeNv(k, v));
        const int rv = ::nghttp3_conn_submit_info(impl_->conn_->h3_, impl_->stream_->sid_,
                                                  nva.data(), nva.size());
        if (rv != 0)
            return false;
        impl_->conn_->need_write_ = true;
        server->schedulePump();
        return true;
    }

    auto ResponseStream::readBody(std::span<char> out, std::stop_token stop)
        -> cobalt::task<std::size_t>
    {
        auto server = impl_->server_.lock();
        if (!server)
            co_return 0UZ;
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        if (out.empty())
            co_return 0UZ;

        auto release_credit = [&]() noexcept
        {
            if (st.held_rx_credit_ > 0ULL && st.recv_buf_.size() <= max_stream_recv_buffer / 2UZ &&
                !conn.closed_ && !st.closed_ && conn.conn_)
            {
                const std::uint64_t credit = st.held_rx_credit_;
                st.held_rx_credit_ = 0ULL;
                (void)::ngtcp2_conn_extend_max_stream_offset(conn.conn_, st.sid_, credit);
                ::ngtcp2_conn_extend_max_offset(conn.conn_, credit);
                conn.need_write_ = true;
                server->schedulePump();
            }
        };

        auto byte_out = std::span(reinterpret_cast<std::byte*>(out.data()), out.size());
        if (const std::size_t got = st.recv_buf_.drain(byte_out); got > 0UZ)
        {
            release_credit();
            co_return got;
        }
        if (st.body_eof_ || st.closed_ || conn.closed_)
            co_return 0UZ;

        auto combined = st.stop_source_.get_token();
        std::stop_callback stop_cb(stop, [&] { st.stop_source_.request_stop(); });
        std::stop_callback wake_cb(
            combined,
            [weak_s = impl_->server_, weak_st = std::weak_ptr(impl_->stream_)]
            {
                if (auto srv = weak_s.lock())
                    asio::post(srv->strand_,
                               [weak_st]
                               {
                                   if (auto ctx = weak_st.lock())
                                       ctx->recv_signal_.abortNow();
                               });
            });

        while (st.recv_buf_.size() == 0UZ && !st.body_eof_ && !st.closed_ && !conn.closed_)
        {
            if (combined.stop_requested())
                throw boost::system::system_error(asio::error::operation_aborted);
            auto [ec] = co_await cobalt::as_tuple(DataWaitOp{st.recv_signal_});
            if (ec)
            {
                st.recv_signal_.reset();
                throw boost::system::system_error(ec);
            }
        }
        const std::size_t got = st.recv_buf_.drain(byte_out);
        release_credit();
        co_return got;
    }

    auto ResponseStream::sendStaticBody(unsigned status, std::string_view content_type,
                                        std::string_view body, const Headers& extra_headers) -> void
    {
        auto server = impl_->server_.lock();
        if (!server || impl_->conn_->closed_ || impl_->stream_->closed_)
            return;
        const bool head_only = impl_->stream_->req_.method_ == "HEAD";
        if (body.empty() || head_only)
        {
            (void)server->submitResponseHeaders(impl_->conn_.get(), impl_->stream_.get(), status,
                                                content_type, body.size(), extra_headers, nullptr);
            server->schedulePump();
            return;
        }
        impl_->stream_->static_body_.assign(body);
        impl_->stream_->static_off_ = 0UZ;
        ::nghttp3_conn_set_stream_user_data(impl_->conn_->h3_, impl_->stream_->sid_,
                                            impl_->stream_.get());
        nghttp3_data_reader dr{};
        dr.read_data = [](nghttp3_conn*, std::int64_t, nghttp3_vec* vec, std::size_t,
                          std::uint32_t* pflags, void*, void* sud) -> nghttp3_ssize
        {
            auto* st = static_cast<StreamContext*>(sud);
            const std::size_t rem = st->static_body_.size() - st->static_off_;
            if (rem == 0UZ)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            vec[0].base = const_cast<std::uint8_t*>(
                reinterpret_cast<const std::uint8_t*>(st->static_body_.data() + st->static_off_));
            vec[0].len = rem;
            st->static_off_ += rem;
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 1;
        };
        (void)server->submitResponseHeaders(impl_->conn_.get(), impl_->stream_.get(), status,
                                            content_type, body.size(), extra_headers, &dr);
        server->schedulePump();
    }

    auto ResponseStream::errorReply(unsigned status, std::string_view message,
                                    const Headers& extra_headers) -> void
    {
        sendStaticBody(status, "text/plain", message, extra_headers);
    }

    auto ResponseStream::sendStream(unsigned status, std::string_view content_type,
                                    core::http::StreamSource source,
                                    std::optional<std::uint64_t> length,
                                    const Headers& extra_headers, std::stop_token stop)
        -> cobalt::task<void>
    {
        auto server = impl_->server_.lock();
        if (!server || impl_->conn_->closed_ || impl_->stream_->closed_)
            co_return;
        if (impl_->stream_->req_.method_ == "HEAD")
        {
            (void)server->submitResponseHeaders(impl_->conn_.get(), impl_->stream_.get(), status,
                                                content_type, length, extra_headers, nullptr);
            server->schedulePump();
            co_return;
        }
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        auto ring = std::make_shared<d::StreamSendRing>(d::StreamSendRing::default_capacity);
        st.send_ring_ = ring;

        ::nghttp3_conn_set_stream_user_data(conn.h3_, st.sid_, &st);
        nghttp3_data_reader dr{};
        dr.read_data = [](nghttp3_conn*, std::int64_t, nghttp3_vec* vec, std::size_t veccnt,
                          std::uint32_t* pflags, void*, void* sud) -> nghttp3_ssize
        {
            auto* ctx = static_cast<StreamContext*>(sud);
            if (!ctx->send_ring_ || ctx->send_ring_->closed())
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            std::array<nghttp3_vec, 2> tmp{};
            const auto [count, is_eof] = ctx->send_ring_->takeReadable(tmp);
            if (count == 0UZ)
            {
                if (is_eof)
                {
                    *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    return 0;
                }
                return NGHTTP3_ERR_WOULDBLOCK;
            }
            const std::size_t out_n = std::min(count, veccnt);
            for (std::size_t i = 0UZ; i < out_n; ++i)
                vec[i] = tmp[i];
            if (is_eof)
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return static_cast<nghttp3_ssize>(out_n);
        };

        if (!server->submitResponseHeaders(&conn, &st, status, content_type, length, extra_headers,
                                           &dr))
            co_return;
        server->schedulePump();

        std::uint64_t remaining = length.value_or(0ULL);
        auto combined_stop = st.stop_source_.get_token();
        std::stop_callback stop_cb(stop, [&] { st.stop_source_.request_stop(); });
        std::stop_callback wakeup_cb(
            combined_stop,
            [&] { asio::post(server->strand_, [ring] { ring->producer_signal_.abortNow(); }); });

        while (!length || remaining > 0ULL)
        {
            if (combined_stop.stop_requested() || conn.closed_ || st.closed_ || ring->closed())
                break;
            auto span = ring->writeSpan();
            if (span.empty())
            {
                auto [ec] = co_await cobalt::as_tuple(DataWaitOp{ring->producer_signal_});
                if (ec)
                    break;
                continue;
            }
            const std::size_t limit =
                length ? static_cast<std::size_t>(std::min<std::uint64_t>(remaining, span.size()))
                       : span.size();
            const std::size_t got =
                co_await source(std::span(reinterpret_cast<char*>(span.data()), limit));
            if (got > limit || (length && got == 0UZ))
                throw std::runtime_error("Incomplete HTTP/3 download source");
            if (got == 0UZ)
            {
                ring->markEof();
                break;
            }
            if (length)
                remaining -= got;
            const bool is_eof = length && remaining == 0ULL;
            ring->commitWrite(got, is_eof);
            if (!conn.closed_ && !st.closed_ && conn.h3_)
            {
                ::nghttp3_conn_resume_stream(conn.h3_, st.sid_);
                conn.need_write_ = true;
                server->schedulePump();
            }
        }
        if (!length && !ring->eof())
            ring->markEof();
        if (!conn.closed_ && !st.closed_ && conn.h3_)
        {
            ::nghttp3_conn_resume_stream(conn.h3_, st.sid_);
            conn.need_write_ = true;
            server->schedulePump();
        }
    }

    auto ResponseStream::openStreamResponse(unsigned status, std::string_view content_type,
                                            const Headers& extra_headers) -> bool
    {
        auto server = impl_->server_.lock();
        if (!server || impl_->conn_->closed_ || impl_->stream_->closed_ || !impl_->conn_->h3_)
            return false;
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        auto ring = std::make_shared<d::StreamSendRing>(d::StreamSendRing::default_capacity);
        st.send_ring_ = ring;

        ::nghttp3_conn_set_stream_user_data(conn.h3_, st.sid_, &st);
        nghttp3_data_reader dr{};
        dr.read_data = [](nghttp3_conn*, std::int64_t, nghttp3_vec* vec, std::size_t veccnt,
                          std::uint32_t* pflags, void*, void* sud) -> nghttp3_ssize
        {
            auto* ctx = static_cast<StreamContext*>(sud);
            if (!ctx->send_ring_ || ctx->send_ring_->closed())
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            std::array<nghttp3_vec, 2> tmp{};
            const auto [count, is_eof] = ctx->send_ring_->takeReadable(tmp);
            if (count == 0UZ)
            {
                if (is_eof)
                {
                    *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    return 0;
                }
                return NGHTTP3_ERR_WOULDBLOCK;
            }
            const std::size_t out_n = std::min(count, veccnt);
            for (std::size_t i = 0UZ; i < out_n; ++i)
                vec[i] = tmp[i];
            if (is_eof)
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return static_cast<nghttp3_ssize>(out_n);
        };
        if (!server->submitResponseHeaders(&conn, &st, status, content_type, std::nullopt,
                                           extra_headers, &dr))
            return false;
        st.stream_response_open_ = true;
        server->schedulePump();
        return true;
    }

    auto ResponseStream::writeStreamData(std::span<const char> data, bool eof, std::stop_token stop)
        -> cobalt::task<void>
    {
        auto server = impl_->server_.lock();
        if (!server || !impl_->stream_->stream_response_open_ || !impl_->stream_->send_ring_)
            co_return;
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        auto ring = st.send_ring_;
        auto combined = st.stop_source_.get_token();
        std::stop_callback stop_cb(stop, [&] { st.stop_source_.request_stop(); });
        std::stop_callback wake_cb(combined,
                                   [weak_s = impl_->server_, ring]
                                   {
                                       if (auto srv = weak_s.lock())
                                           asio::post(srv->strand_, [ring]
                                                      { ring->producer_signal_.abortNow(); });
                                   });
        std::size_t pos = 0UZ;
        while (pos < data.size())
        {
            if (combined.stop_requested() || conn.closed_ || st.closed_ || ring->closed())
                throw boost::system::system_error(asio::error::operation_aborted);
            auto span = ring->writeSpan();
            if (span.empty())
            {
                auto [ec] = co_await cobalt::as_tuple(DataWaitOp{ring->producer_signal_});
                if (ec)
                {
                    ring->producer_signal_.reset();
                    throw boost::system::system_error(ec);
                }
                continue;
            }
            const std::size_t take = std::min(span.size(), data.size() - pos);
            std::memcpy(span.data(), data.data() + pos, take);
            pos += take;
            const bool done = eof && pos == data.size();
            ring->commitWrite(take, done);
            if (!conn.closed_ && !st.closed_ && conn.h3_)
            {
                ::nghttp3_conn_resume_stream(conn.h3_, st.sid_);
                conn.need_write_ = true;
                server->schedulePump();
            }
        }
        if (eof && !ring->eof())
        {
            ring->markEof();
            if (!conn.closed_ && !st.closed_ && conn.h3_)
            {
                ::nghttp3_conn_resume_stream(conn.h3_, st.sid_);
                conn.need_write_ = true;
                server->schedulePump();
            }
        }
    }

    auto ResponseStream::finishStreamResponse() noexcept -> void
    {
        auto server = impl_->server_.lock();
        if (!server || !impl_->stream_->stream_response_open_ || !impl_->stream_->send_ring_)
            return;
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        st.stream_response_open_ = false;
        if (!st.send_ring_->eof())
            st.send_ring_->markEof();
        if (!conn.closed_ && !st.closed_ && conn.h3_)
        {
            ::nghttp3_conn_resume_stream(conn.h3_, st.sid_);
            conn.need_write_ = true;
            server->schedulePump();
        }
    }

    auto ResponseStream::interrupt() noexcept -> void { resetStream(h3_request_cancelled); }

    auto ResponseStream::resetStream(std::uint64_t code) noexcept -> void
    {
        auto server = impl_->server_.lock();
        auto& conn = *impl_->conn_;
        auto& st = *impl_->stream_;
        st.closed_ = true;
        st.body_eof_ = true;
        st.stop_source_.request_stop();
        st.recv_signal_.abortNow();
        if (st.send_ring_)
            st.send_ring_->producer_signal_.abortNow();
        if (server)
        {
            server->resetStream(&conn, st.sid_, code);
            server->schedulePump();
        }
    }

    Server::Server(Executor executor, core::http::Config& config, ServerOptions options)
        : executor_(executor), config_(config),
          impl_(std::make_shared<Impl>(executor, config, std::move(options)))
    {
    }

    Server::~Server() = default;

    auto Server::port() const noexcept -> std::uint16_t { return impl_->bound_port_; }

    auto Server::stats() const noexcept -> ConnectionStats
    {
        std::lock_guard lock(impl_->stats_mu_);
        ConnectionStats out = impl_->retired_stats_;
        out.pkt_sent_ += impl_->active_stats_.pkt_sent_;
        out.pkt_lost_ += impl_->active_stats_.pkt_lost_;
        out.uso_trips_ += impl_->active_stats_.uso_trips_;
        out.uso_latched_ = out.uso_latched_ || impl_->active_stats_.uso_latched_;
        out.max_tx_udp_payload_size_ =
            std::max(out.max_tx_udp_payload_size_, impl_->active_stats_.max_tx_udp_payload_size_);
        return out;
    }

    void Server::initSSL(std::string_view chain, std::string_view key)
    {
        if (chain.empty() || key.empty())
            throw std::invalid_argument("HTTP/3 requires explicit TLS certificate and key");
        if (impl_->ssl_ctx_)
        {
            ::SSL_CTX_free(impl_->ssl_ctx_);
            impl_->ssl_ctx_ = nullptr;
        }
        SSL_CTX* ctx = ::SSL_CTX_new(::TLS_server_method());
        if (!ctx)
            throw std::runtime_error("Failed to create HTTP/3 SSL_CTX");
        if (::SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
            !loadCertChain(ctx, chain) || !loadPrivateKey(ctx, key) ||
            ::SSL_CTX_check_private_key(ctx) != 1)
        {
            ::SSL_CTX_free(ctx);
            throw std::runtime_error("Invalid HTTP/3 TLS certificate or private key");
        }
        ::SSL_CTX_set_alpn_select_cb(ctx, alpnSelectCb, nullptr);
        impl_->ssl_ctx_ = ctx;
    }

    void Server::addHandler(std::string_view method, std::string_view pattern, Handler handler,
                            RouteOptions options)
    {
        impl_->routers_[utils::string::toUpperAscii(method)].insert(
            pattern, RouteEntry{.handler_ = std::move(handler), .options_ = options});
    }

    void Server::addHandler(std::string_view method, std::string_view pattern, Handler handler,
                            std::size_t body_limit)
    {
        addHandler(method, pattern, std::move(handler),
                   RouteOptions{.body_limit_ = body_limit, .streaming_request_ = false});
    }

    void Server::setAuthorizationHandler(AuthorizationHandler handler)
    {
        impl_->auth_handler_ = std::move(handler);
    }

    void Server::setLogger(std::shared_ptr<spdlog::logger> logger)
    {
        impl_->logger_ = std::move(logger);
    }

    void Server::prepare(const asio::ip::udp::endpoint& endpoint)
    {
        impl_->sock_.open(endpoint.protocol());
        boost::system::error_code ec;
        if (endpoint.address().is_v6())
            std::ignore = impl_->sock_.set_option(asio::ip::v6_only(false), ec);
        impl_->sock_.bind(endpoint);
        impl_->sock_.non_blocking(true);
        d::setSocketBuffers(impl_->sock_, 16 * 1024 * 1024, 16 * 1024 * 1024);
        impl_->sender_.init(impl_->sock_,
                            d::effectiveUsoMode(impl_->uso_mode_, impl_->max_udp_payload_));
        const auto bound = impl_->sock_.local_endpoint();
        impl_->bound_port_ = bound.port();
        impl_->local_len_ = static_cast<int>(bound.size());
        std::memcpy(&impl_->local_addr_, bound.data(), bound.size());
    }

    void Server::start(std::function<void(std::exception_ptr)> on_error)
    {
        impl_->on_error_ = std::move(on_error);
        asio::post(impl_->strand_,
                   [self = impl_]
                   {
                       self->loop_running_ = true;
                       self->armRead();
                   });
    }

    void Server::requestStop(std::chrono::steady_clock::time_point deadline)
    {
        impl_->draining_.store(true);
        asio::post(impl_->strand_,
                   [self = impl_, deadline]
                   {
                       if (self->active_handlers_ == 0UZ)
                       {
                           self->closeAllForDrain();
                           return;
                       }
                       for (auto& conn : self->conns_)
                       {
                           if (conn->h3_ && !conn->closed_ &&
                               ::nghttp3_conn_submit_shutdown_notice(conn->h3_) == 0)
                               conn->need_write_ = true;
                       }
                       self->schedulePump();
                       self->drain_done_ = [self] { self->closeAllForDrain(); };
                       self->drain_timer_armed_ = true;
                       self->drain_timer_.expires_at(deadline);
                       self->drain_timer_.async_wait(
                           [self](boost::system::error_code ec)
                           {
                               self->drain_timer_armed_ = false;
                               if (!ec)
                                   self->closeAllForDrain();
                           });
                       self->armTimer(d::nowNs());
                       self->armRead();
                   });
    }
} // namespace netdisk::core::http3
