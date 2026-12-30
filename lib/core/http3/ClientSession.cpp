#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "StreamBuffer.hpp"
#include "UdpTransport.hpp"
#include "netdisk-cpp/core/http3/ByteRingBuffer.hpp"
#include "netdisk-cpp/core/http3/DataSignal.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/result.hpp>
#include <boost/cobalt/spawn.hpp>
#include <boost/cobalt/task.hpp>

#ifndef NGHTTP3_NO_SSIZE_T
    #define NGHTTP3_NO_SSIZE_T
#endif
#include <nghttp3/nghttp3.h>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <boost/scope/scope_exit.hpp>

namespace netdisk::core::http3
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace d = detail;

        constexpr std::size_t dgram_slot_size = 2048UZ;
        constexpr std::size_t max_out_pool_slots = 256UZ;
        constexpr std::size_t max_stream_pending_bytes = 8UZ * 1024UZ * 1024UZ;
        constexpr std::uint64_t quic_uni_stream_max = 3ULL;
        constexpr std::uint64_t quic_idle_timeout_ns = 30ULL * NGTCP2_SECONDS;
        constexpr std::uint32_t max_alt_svc_age_sec = 86400U;
        constexpr std::size_t max_cached_sessions = 128UZ;
        constexpr std::uint64_t h3_request_cancelled = 0x010CULL;
        constexpr std::uint64_t h3_no_error = 0x0100ULL;

        struct DgramSlot
        {
                std::array<std::byte, dgram_slot_size> data_{};
                std::vector<std::byte> overflow_;
                std::size_t off_{0};
                std::size_t len_{0};
                std::size_t seg_{0};
                bool use_uso_{false};

                [[nodiscard]] auto ptr() const noexcept -> const std::byte*
                {
                    return overflow_.empty() ? data_.data() : overflow_.data();
                }
        };

        auto ensureNgtcp2CryptoInit() noexcept -> void
        {
            static std::once_flag once;
            std::call_once(once, []() noexcept { (void)::ngtcp2_crypto_ossl_init(); });
        }

        auto toNs(std::chrono::steady_clock::time_point tp) noexcept -> ngtcp2_tstamp
        {
            const auto ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch());
            return static_cast<ngtcp2_tstamp>(std::max<std::int64_t>(0, ns.count()));
        }

        auto parseStatus(std::string_view value) noexcept -> unsigned
        {
            const auto parsed = utils::string::parseUint64(value);
            if (!parsed || *parsed > 999ULL)
                return 0U;
            return static_cast<unsigned>(*parsed);
        }

        auto fillSockAddr(const asio::ip::udp::endpoint& ep,
                          std::array<std::byte, sizeof(sockaddr_storage)>& storage) noexcept
            -> ngtcp2_addr
        {
            storage.fill(std::byte{0});
            const std::size_t len = std::min(ep.size(), storage.size());
            std::memcpy(storage.data(), ep.data(), len);
            ngtcp2_addr addr{};
            addr.addr = reinterpret_cast<ngtcp2_sockaddr*>(storage.data());
            addr.addrlen = static_cast<ngtcp2_socklen>(len);
            return addr;
        }

        auto lastOpenSslError(std::string_view prefix) -> std::string
        {
            const unsigned long code = ::ERR_get_error();
            if (code == 0UL)
                return std::string(prefix);
            std::array<char, 256> buf{};
            ::ERR_error_string_n(code, buf.data(), buf.size());
            return std::string(prefix) + ": " + buf.data();
        }

        struct SessionTicketCache
        {
                std::mutex mu_;
                std::unordered_map<std::string, std::shared_ptr<SSL_SESSION>> entries_;
                std::deque<std::string> order_;

                auto store(const std::string& key, SSL_SESSION* session) -> void
                {
                    if (key.empty() || !session)
                        return;
                    std::shared_ptr<SSL_SESSION> wrapped(session, ::SSL_SESSION_free);
                    std::lock_guard lock(mu_);
                    auto [it, inserted] = entries_.insert_or_assign(key, std::move(wrapped));
                    if (inserted)
                    {
                        order_.push_back(key);
                        while (order_.size() > max_cached_sessions)
                        {
                            entries_.erase(order_.front());
                            order_.pop_front();
                        }
                    }
                }

                auto acquire(const std::string& key) -> SSL_SESSION*
                {
                    std::lock_guard lock(mu_);
                    if (auto it = entries_.find(key); it != entries_.end())
                    {
                        if (::SSL_SESSION_up_ref(it->second.get()) == 1)
                            return it->second.get();
                    }
                    return nullptr;
                }
        };

        auto ticketCache() -> SessionTicketCache&
        {
            static SessionTicketCache cache;
            return cache;
        }

        auto cacheKeyIndex() -> int
        {
            static const int idx =
                ::SSL_get_ex_new_index(0, nullptr, nullptr, nullptr,
                                       [](void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*)
                                       { delete static_cast<std::string*>(ptr); });
            return idx;
        }

        auto onNewTlsSession(SSL* ssl, SSL_SESSION* session) -> int
        {
            auto* key = static_cast<std::string*>(::SSL_get_ex_data(ssl, cacheKeyIndex()));
            if (!key || key->empty())
                return 0;
            // Ownership transfers to SessionTicketCache when returning 1.
            ticketCache().store(*key, session);
            return 1;
        }

        auto loadPemRoots(SSL_CTX* ctx, std::string_view pem) -> bool
        {
            X509_STORE* store = ::SSL_CTX_get_cert_store(ctx);
            if (!store)
                return false;
            BIO* bio = ::BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
            if (!bio)
                return false;
            std::size_t loaded = 0UZ;
            while (X509* cert = ::PEM_read_bio_X509(bio, nullptr, nullptr, nullptr))
            {
                const int rc = ::X509_STORE_add_cert(store, cert);
                ::X509_free(cert);
                if (rc == 1)
                    ++loaded;
                else
                    ::ERR_clear_error();
            }
            ::BIO_free(bio);
            ::ERR_clear_error();
            return loaded > 0UZ;
        }

        auto createTlsClientContext(const ClientTlsOptions& opts) -> SSL_CTX*
        {
            SSL_CTX* ctx = ::SSL_CTX_new(::TLS_client_method());
            if (!ctx)
                throw std::runtime_error(lastOpenSslError("Failed to create HTTP/3 SSL_CTX"));
            if (::SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1)
            {
                ::SSL_CTX_free(ctx);
                throw std::runtime_error(lastOpenSslError("Failed to enforce TLS 1.3 for HTTP/3"));
            }
            if (opts.verify_peer_)
            {
                ::SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
                if (!opts.trust_.pem().empty())
                {
                    if (!loadPemRoots(ctx, opts.trust_.pem()))
                    {
                        ::SSL_CTX_free(ctx);
                        throw std::runtime_error("Failed to load CA certificates for HTTP/3");
                    }
                }
                else
                {
                    ::SSL_CTX_set_default_verify_paths(ctx);
                }
            }
            else
            {
                if (!opts.trust_.pem().empty())
                {
                    ::SSL_CTX_free(ctx);
                    throw std::invalid_argument("--tls-ca-file requires TLS peer verification");
                }
                ::SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
            }
            ::SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT |
                                                      SSL_SESS_CACHE_NO_INTERNAL_STORE);
            ::SSL_CTX_sess_set_new_cb(ctx, onNewTlsSession);
            return ctx;
        }

        auto acquireTlsClientContext(const ClientTlsOptions& opts) -> std::shared_ptr<SSL_CTX>
        {
            std::string key;
            key.reserve(2UZ + opts.trust_.pem().size());
            key.push_back(opts.verify_peer_ ? '1' : '0');
            key.push_back('\0');
            key.append(opts.trust_.pem());

            static std::mutex cache_mu;
            static std::unordered_map<std::string, std::shared_ptr<SSL_CTX>> cache;
            std::lock_guard lock(cache_mu);
            if (auto it = cache.find(key); it != cache.end())
                return it->second;
            std::shared_ptr<SSL_CTX> ctx(createTlsClientContext(opts), ::SSL_CTX_free);
            cache.emplace(std::move(key), ctx);
            return ctx;
        }

        struct WaitSignal
        {
                std::shared_ptr<asio::steady_timer> timer_;
                bool notified_{false};

                explicit WaitSignal(const asio::any_io_executor& ex)
                    : timer_(std::make_shared<asio::steady_timer>(ex))
                {
                }

                auto notify() noexcept -> void
                {
                    if (!notified_)
                    {
                        notified_ = true;
                        timer_->cancel();
                    }
                }

                auto waitUntil(std::chrono::steady_clock::time_point deadline,
                               std::stop_token stop = {}) -> cobalt::promise<void>
                {
                    if (stop.stop_requested())
                        throw boost::system::system_error(asio::error::operation_aborted);
                    if (notified_)
                    {
                        notified_ = false;
                        co_return;
                    }
                    std::stop_callback stop_cb(stop, [timer = timer_, ex = timer_->get_executor()]
                                               { asio::post(ex, [timer] { timer->cancel(); }); });
                    timer_->expires_at(deadline);
                    static_cast<void>(
                        co_await cobalt::as_tuple(timer_->async_wait(cobalt::use_op)));
                    if (stop.stop_requested())
                        throw boost::system::system_error(asio::error::operation_aborted);
                    notified_ = false;
                }

                auto wait(std::stop_token stop = {}) -> cobalt::promise<void>
                {
                    while (!notified_)
                    {
                        if (stop.stop_requested())
                            throw boost::system::system_error(asio::error::operation_aborted);
                        std::stop_callback stop_cb(
                            stop, [timer = timer_, ex = timer_->get_executor()]
                            { asio::post(ex, [timer] { timer->cancel(); }); });
                        timer_->expires_at(std::chrono::steady_clock::time_point::max());
                        static_cast<void>(
                            co_await cobalt::as_tuple(timer_->async_wait(cobalt::use_op)));
                        if (stop.stop_requested())
                            throw boost::system::system_error(asio::error::operation_aborted);
                    }
                    notified_ = false;
                }
        };
    } // namespace

    auto parseAltSvcH3(std::string_view header_value, std::uint16_t origin_port)
        -> std::optional<AltSvcH3Hint>
    {
        const auto trimmed = utils::string::trimAsciiOws(header_value);
        if (trimmed.empty())
            return std::nullopt;
        if (utils::string::iequalsAscii(trimmed, "clear"))
            return AltSvcH3Hint{.clear_ = true, .port_ = origin_port, .max_age_sec_ = 0U};

        std::size_t pos = 0UZ;
        while (pos <= trimmed.size())
        {
            const std::size_t comma = trimmed.find(',', pos);
            const std::string_view entry = utils::string::trimAsciiOws(
                comma == std::string_view::npos ? trimmed.substr(pos)
                                                : trimmed.substr(pos, comma - pos));
            if (entry.starts_with("h3=\"") || entry.starts_with("H3=\""))
            {
                const std::size_t end_q = entry.find('"', 4UZ);
                if (end_q != std::string_view::npos)
                {
                    const std::string_view authority = entry.substr(4UZ, end_q - 4UZ);
                    // Restrict to same-origin ":port" to prevent cross-host redirection.
                    if (authority.starts_with(':'))
                    {
                        const auto parsed_port = utils::string::parseUint64(authority.substr(1UZ));
                        if (parsed_port && *parsed_port > 0 && *parsed_port <= 65535)
                        {
                            std::uint32_t max_age = max_alt_svc_age_sec;
                            const auto params = entry.substr(end_q + 1UZ);
                            if (const auto ma_pos = params.find("ma=");
                                ma_pos != std::string_view::npos)
                            {
                                std::size_t end_num = ma_pos + 3UZ;
                                while (end_num < params.size() && params[end_num] >= '0' &&
                                       params[end_num] <= '9')
                                    ++end_num;
                                if (const auto ma_val = utils::string::parseUint64(
                                        params.substr(ma_pos + 3UZ, end_num - ma_pos - 3UZ)))
                                    max_age = static_cast<std::uint32_t>(
                                        std::min<std::uint64_t>(*ma_val, max_alt_svc_age_sec));
                            }
                            if (max_age == 0U)
                                return AltSvcH3Hint{
                                    .clear_ = true, .port_ = origin_port, .max_age_sec_ = 0U};
                            return AltSvcH3Hint{
                                .clear_ = false,
                                .port_ = static_cast<std::uint16_t>(*parsed_port),
                                .max_age_sec_ = max_age,
                            };
                        }
                    }
                }
            }
            if (comma == std::string_view::npos)
                break;
            pos = comma + 1UZ;
        }
        return std::nullopt;
    }

    struct ClientStreamHandle::State
    {
            std::int64_t stream_id_{-1};
            ResponseHeaders headers_;
            unsigned interim_status_{0};
            bool headers_done_{false};
            bool eof_{false};
            bool closed_by_caller_{false};
            std::exception_ptr error_;

            std::string request_body_;
            std::size_t request_body_off_{0};
            std::shared_ptr<d::StreamSendRing> send_ring_;
            bool has_pending_trailers_{false};
            bool trailers_submitted_{false};

            std::span<std::byte> direct_out_;
            std::size_t direct_written_{0};
            ByteRingBuffer pending_;
            std::uint64_t held_rx_credit_{0};

            WaitSignal interim_signal_;
            WaitSignal headers_signal_;
            DataSignal data_signal_;

            explicit State(const asio::any_io_executor& ex)
                : interim_signal_(ex), headers_signal_(ex)
            {
            }

            [[nodiscard]] auto pendingSize() const noexcept -> std::size_t
            {
                return pending_.size();
            }

            auto appendPending(const std::byte* data, std::size_t len) -> void
            {
                pending_.append(data, len);
            }

            auto drainPending(std::span<std::byte> out) noexcept -> std::size_t
            {
                return pending_.drain(out);
            }
    };

    struct ClientSession::Impl
    {
            asio::any_io_executor executor_;
            asio::ip::udp::socket udp_sock_;
            asio::ip::udp::endpoint peer_ep_;
            std::array<std::byte, sizeof(sockaddr_storage)> local_addr_storage_{};
            std::array<std::byte, sizeof(sockaddr_storage)> remote_addr_storage_{};
            ngtcp2_path path_{};

            std::shared_ptr<SSL_CTX> ssl_ctx_;
            SSL* ssl_{nullptr};
            ngtcp2_crypto_ossl_ctx* ossl_ctx_{nullptr};
            ngtcp2_crypto_conn_ref conn_ref_{};
            ngtcp2_conn* conn_{nullptr};
            nghttp3_conn* h3_{nullptr};

            std::unordered_map<std::int64_t, std::shared_ptr<ClientStreamHandle::State>> streams_;
            std::int64_t single_sid_{-1};
            ClientStreamHandle::State* single_stream_{nullptr};

            std::size_t max_udp_payload_{d::default_max_udp_payload};
            std::size_t min_uso_pkts_{32UZ};
            std::size_t max_uso_pkts_{45UZ};
            d::HighResTimerGuard timer_guard_;
            d::UdpSender sender_;
            d::UsoState uso_;
            std::uint64_t total_acked_bytes_{0};
            std::vector<std::byte> rx_buf_;
            std::array<std::byte, d::uso_max_datagram> tx_buf_{};
            std::deque<DgramSlot> out_dgrams_;
            std::vector<DgramSlot> out_pool_;
            std::chrono::steady_clock::time_point armed_deadline_ =
                std::chrono::steady_clock::time_point::max();

            bool in_rx_burst_{false};
            ngtcp2_tstamp current_rx_ts_{0};
            std::uint64_t pending_conn_credit_{0};
            std::int64_t pending_stream_sid_{-1};
            std::uint64_t pending_stream_credit_{0};
            std::unordered_map<std::int64_t, std::uint64_t> pending_stream_credits_;
            std::vector<DataCompletion> pending_data_wakes_;
            std::vector<DataCompletion> flushing_data_wakes_;

            WaitSignal pump_signal_;
            WaitSignal write_signal_;
            WaitSignal handshake_signal_;

            bool closed_{false};
            bool draining_{false};
            bool goaway_received_{false};
            bool retiring_{};
            std::weak_ptr<ClientSession> owner_;
            std::vector<std::shared_ptr<asio::steady_timer>> drain_waiters_;

            void checkDrain() noexcept
            {
                if (!retiring_ || !streams_.empty() || closed_)
                    return;
                // Do not close the QUIC connection inside a library callback.
                asio::post(executor_,
                           [weak = owner_]
                           {
                               if (auto owner = weak.lock())
                                   owner->close();
                           });
            }
            bool handshake_done_{false};
            bool session_reused_{false};
            ConnectionStats last_stats_{};
            std::exception_ptr handshake_error_;
            std::vector<std::shared_ptr<asio::steady_timer>> credit_waiters_;

            void notifyCredit(std::uint64_t count = UINT64_MAX) noexcept
            {
                for (auto& timer : credit_waiters_)
                {
                    if (!count)
                        break;
                    if (timer->cancel())
                        --count;
                }
            }
            ngtcp2_ccerr last_error_{};

            Impl(asio::any_io_executor ex, const asio::ip::udp::endpoint& peer,
                 std::string_view sni_host, const ClientTlsOptions& tls_opts,
                 std::chrono::milliseconds timeout, std::size_t max_udp_payload,
                 std::string_view uso_mode)
                : executor_(std::move(ex)), udp_sock_(executor_), peer_ep_(peer),
                  ssl_ctx_(acquireTlsClientContext(tls_opts)),
                  max_udp_payload_(std::clamp(max_udp_payload, 1200UZ, d::max_allowed_udp_payload)),
                  pump_signal_(executor_), write_signal_(executor_), handshake_signal_(executor_)
            {
                ensureNgtcp2CryptoInit();
                ::ngtcp2_ccerr_default(&last_error_);

                boost::system::error_code ec;
                udp_sock_.open(peer_ep_.protocol());
                if (udp_sock_.connect(peer_ep_, ec))
                    throw Failure(FailureKind::unavailable, ec.message(), ec.value());
                udp_sock_.non_blocking(true);
                d::setSocketBuffers(udp_sock_, 8 * 1024 * 1024, 8 * 1024 * 1024);
                sender_.init(udp_sock_,
                             d::effectiveUsoMode(d::parseUsoMode(uso_mode), max_udp_payload_));
                if (max_udp_payload_ > d::default_max_udp_payload)
                {
                    const std::size_t per_batch =
                        std::max<std::size_t>(1UZ, d::uso_max_datagram / max_udp_payload_);
                    min_uso_pkts_ = std::max<std::size_t>(2UZ, per_batch);
                    max_uso_pkts_ = std::max<std::size_t>(2UZ, per_batch);
                }

                const auto local_ep = udp_sock_.local_endpoint(ec);
                if (ec)
                    throw boost::system::system_error(ec);
                path_.local = fillSockAddr(local_ep, local_addr_storage_);
                path_.remote = fillSockAddr(peer_ep_, remote_addr_storage_);

                ngtcp2_cid dcid{};
                ngtcp2_cid scid{};
                dcid.datalen = NGTCP2_MAX_CIDLEN;
                scid.datalen = NGTCP2_MAX_CIDLEN;
                if (::RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1 ||
                    ::RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1)
                    throw std::runtime_error("Failed to generate QUIC connection IDs");

                ngtcp2_settings settings{};
                ::ngtcp2_settings_default(&settings);
                settings.initial_ts = d::nowNs();
                settings.handshake_timeout =
                    timeout.count() > 0
                        ? (static_cast<ngtcp2_duration>(timeout.count()) * NGTCP2_MILLISECONDS)
                        : (10ULL * NGTCP2_SECONDS);
                settings.max_window = d::conn_rx_window;
                settings.max_stream_window = 0U;
                settings.max_tx_udp_payload_size = max_udp_payload_;
                settings.no_pmtud = max_udp_payload_ > d::default_max_udp_payload ? 1 : 0;
                if (max_udp_payload_ > d::default_max_udp_payload)
                    settings.no_tx_udp_payload_size_shaping = 1;
                settings.cc_algo = NGTCP2_CC_ALGO_CUBIC;
                settings.ack_thresh = d::quic_ack_thresh;
                sockaddr_storage remote_ss{};
                std::memcpy(&remote_ss, remote_addr_storage_.data(), sizeof(remote_ss));
                if (d::isLoopbackSockAddr(remote_ss))
                    settings.initial_rtt = d::loopback_initial_rtt_ns;

                ngtcp2_transport_params params{};
                ::ngtcp2_transport_params_default(&params);
                params.initial_max_streams_bidi = 0U;
                params.initial_max_stream_data_bidi_remote = 0U;
                params.initial_max_streams_uni = quic_uni_stream_max;
                params.initial_max_stream_data_uni = d::uni_stream_rx_window;
                params.initial_max_data = d::conn_rx_window;
                params.initial_max_stream_data_bidi_local = d::bidi_stream_rx_window;
                params.max_idle_timeout = quic_idle_timeout_ns;
                params.max_ack_delay = d::quic_max_ack_delay_ns;

                ngtcp2_callbacks cbs{};
                cbs.client_initial = ngtcp2_crypto_client_initial_cb;
                cbs.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
                cbs.handshake_completed = onQuicHandshakeCompleted;
                cbs.encrypt = ngtcp2_crypto_encrypt_cb;
                cbs.decrypt = ngtcp2_crypto_decrypt_cb;
                cbs.hp_mask = ngtcp2_crypto_hp_mask_cb;
                cbs.recv_stream_data = onQuicRecvStreamData;
                cbs.acked_stream_data_offset = onQuicAckedStreamData;
                cbs.stream_close = onQuicStreamClose;
                cbs.recv_retry = ngtcp2_crypto_recv_retry_cb;
                cbs.extend_max_local_streams_bidi = onQuicExtendMaxLocalStreamsBidi;
                cbs.rand = onQuicRand;
                cbs.get_new_connection_id = onQuicGetNewCid;
                cbs.update_key = ngtcp2_crypto_update_key_cb;
                cbs.stream_reset = onQuicStreamReset;
                cbs.extend_max_stream_data = onQuicExtendMaxStreamData;
                cbs.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
                cbs.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
                cbs.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
                cbs.stream_stop_sending = onQuicStreamStopSending;
                cbs.recv_stop_sending = onPeerStopSending;
                cbs.recv_rx_key = onQuicRecvRxKey;

                const int rc =
                    ::ngtcp2_conn_client_new(&conn_, &dcid, &scid, &path_, NGTCP2_PROTO_VER_V1,
                                             &cbs, &settings, &params, nullptr, this);
                if (rc != 0 || !conn_)
                    throw std::runtime_error(std::string("Failed to create ngtcp2 client: ") +
                                             ::ngtcp2_strerror(rc));

                conn_ref_.get_conn = getConnFromRef;
                conn_ref_.user_data = this;

                ssl_ = ::SSL_new(ssl_ctx_.get());
                if (!ssl_)
                    throw std::runtime_error(lastOpenSslError("Failed to create QUIC TLS SSL"));
                SSL_set_app_data(ssl_, &conn_ref_);
                ::SSL_set_connect_state(ssl_);

                static constexpr unsigned char alpn_h3[] = {2, 'h', '3'};
                if (::SSL_set_alpn_protos(ssl_, alpn_h3, sizeof(alpn_h3)) != 0)
                    throw std::runtime_error("Failed to set ALPN h3 for HTTP/3");

                if (!sni_host.empty())
                {
                    const std::string host_str(sni_host);
                    boost::system::error_code ip_ec;
                    static_cast<void>(asio::ip::make_address(host_str, ip_ec));
                    if (ip_ec && ::SSL_set_tlsext_host_name(ssl_, host_str.c_str()) != 1)
                        throw std::runtime_error("Failed to set SNI host for HTTP/3");
                    if (tls_opts.verify_peer_)
                    {
                        X509_VERIFY_PARAM* param = ::SSL_get0_param(ssl_);
                        if (ip_ec)
                            (void)::X509_VERIFY_PARAM_set1_host(param, host_str.c_str(),
                                                                host_str.size());
                        else
                            (void)::X509_VERIFY_PARAM_set1_ip_asc(param, host_str.c_str());
                    }
                }

                std::string cache_key = utils::string::toLowerAscii(
                    sni_host.empty() ? peer.address().to_string() : sni_host);
                cache_key.push_back(':');
                cache_key.append(std::to_string(peer.port()));
                cache_key.append(tls_opts.verify_peer_ ? "|1|" : "|0|");
                cache_key.append(tls_opts.trust_.pem());
                if (SSL_SESSION* cached = ticketCache().acquire(cache_key))
                {
                    (void)::SSL_set_session(ssl_, cached);
                    ::SSL_SESSION_free(cached);
                }
                (void)::SSL_set_ex_data(ssl_, cacheKeyIndex(),
                                        new std::string(std::move(cache_key)));

                if (::ngtcp2_crypto_ossl_ctx_new(&ossl_ctx_, ssl_) != 0 || !ossl_ctx_)
                    throw std::runtime_error("Failed to create ngtcp2_crypto_ossl_ctx");
                ::ngtcp2_conn_set_tls_native_handle(conn_, ossl_ctx_);
                if (::ngtcp2_crypto_ossl_configure_client_session(ssl_) != 0)
                    throw std::runtime_error("Failed to configure OpenSSL QUIC-TLS callbacks");
            }

            ~Impl()
            {
                if (h3_)
                {
                    ::nghttp3_conn_del(h3_);
                    h3_ = nullptr;
                }
                streams_.clear();
                single_sid_ = -1;
                single_stream_ = nullptr;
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
                ssl_ctx_.reset();
                boost::system::error_code ignored;
                std::ignore = udp_sock_.close(ignored);
            }

            [[nodiscard]] auto findStream(std::int64_t sid) const noexcept
                -> ClientStreamHandle::State*
            {
                if (single_stream_ && sid == single_sid_)
                    return single_stream_;
                if (auto it = streams_.find(sid); it != streams_.end())
                    return it->second.get();
                return nullptr;
            }

            auto trackSingleStream(std::int64_t sid, ClientStreamHandle::State* st) noexcept -> void
            {
                if (streams_.size() == 1UZ)
                {
                    single_sid_ = sid;
                    single_stream_ = st;
                }
                else
                {
                    single_sid_ = -1;
                    single_stream_ = nullptr;
                }
            }

            auto untrackStream(std::int64_t sid) noexcept -> void
            {
                checkDrain();
                if (single_sid_ == sid)
                {
                    single_sid_ = -1;
                    single_stream_ = nullptr;
                }
                if (streams_.size() == 1UZ)
                {
                    auto it = streams_.begin();
                    single_sid_ = it->first;
                    single_stream_ = it->second.get();
                }
            }

            static auto getConnFromRef(ngtcp2_crypto_conn_ref* ref) noexcept -> ngtcp2_conn*
            {
                return static_cast<Impl*>(ref->user_data)->conn_;
            }

            auto notifyData(ClientStreamHandle::State& st) noexcept -> void
            {
                if (in_rx_burst_)
                    st.data_signal_.notifyDeferred(pending_data_wakes_);
                else
                    st.data_signal_.notifyNow();
            }

            auto flushDataWakes() noexcept -> void
            {
                if (pending_data_wakes_.empty())
                    return;
                flushing_data_wakes_.swap(pending_data_wakes_);
                for (auto& h : flushing_data_wakes_)
                    h(boost::system::error_code{});
                flushing_data_wakes_.clear();
            }

            auto snapshotStats() noexcept -> ConnectionStats
            {
                if (conn_)
                {
                    ngtcp2_conn_info ci{};
                    ::ngtcp2_conn_get_conn_info(conn_, &ci);
                    last_stats_.pkt_sent_ = ci.pkt_sent;
                    last_stats_.pkt_lost_ = ci.pkt_lost;
                    last_stats_.uso_trips_ = uso_.trips_;
                    last_stats_.uso_latched_ = uso_.latched_;
                    last_stats_.max_tx_udp_payload_size_ =
                        ::ngtcp2_conn_get_max_tx_udp_payload_size(conn_);
                    last_stats_.session_reused_ = session_reused_;
                }
                return last_stats_;
            }

            auto failAll(std::exception_ptr err) noexcept -> void
            {
                if (closed_)
                    return;
                (void)snapshotStats();
                closed_ = true;
                boost::system::error_code ignored;
                std::ignore = udp_sock_.close(ignored);
                notifyCredit();
                for (auto& timer : drain_waiters_)
                    timer->cancel();
                if (!handshake_done_ && !handshake_error_)
                    handshake_error_ = err;
                for (auto& [id, st] : streams_)
                {
                    (void)id;
                    if (!st->error_ && !st->eof_)
                        st->error_ = err;
                    st->eof_ = true;
                    if (st->send_ring_)
                        st->send_ring_->markClosed(pending_data_wakes_);
                    st->interim_signal_.notify();
                    st->headers_signal_.notify();
                    notifyData(*st);
                }
                flushDataWakes();
                streams_.clear();
                single_sid_ = -1;
                single_stream_ = nullptr;
                handshake_signal_.notify();
                pump_signal_.notify();
                write_signal_.notify();
            }

            auto sendConnectionCloseBestEffort() noexcept -> void
            {
                if (draining_ || !conn_ || !udp_sock_.is_open())
                    return;
                std::array<std::uint8_t, NGTCP2_MAX_UDP_PAYLOAD_SIZE> buf{};
                const auto n = ::ngtcp2_conn_write_connection_close(
                    conn_, nullptr, nullptr, buf.data(), buf.size(), &last_error_, d::nowNs());
                if (n > 0)
                {
                    boost::system::error_code ignored;
                    (void)udp_sock_.send(asio::buffer(buf.data(), static_cast<std::size_t>(n)), 0,
                                         ignored);
                }
            }

            auto allocOutSlot(const std::byte* data, std::size_t len, std::size_t seg, bool use_uso)
                -> DgramSlot
            {
                DgramSlot slot;
                if (!out_pool_.empty())
                {
                    slot = std::move(out_pool_.back());
                    out_pool_.pop_back();
                }
                if (len <= slot.data_.size())
                {
                    slot.overflow_.clear();
                    if (len > 0UZ)
                        std::memcpy(slot.data_.data(), data, len);
                }
                else
                {
                    slot.overflow_.assign(data, data + len);
                }
                slot.off_ = 0UZ;
                slot.len_ = len;
                slot.seg_ = seg;
                slot.use_uso_ = use_uso;
                return slot;
            }

            auto recycleOutSlot(DgramSlot&& slot) noexcept -> void
            {
                if (out_pool_.size() < max_out_pool_slots && slot.overflow_.empty())
                {
                    slot.off_ = 0UZ;
                    slot.len_ = 0UZ;
                    slot.seg_ = 0UZ;
                    slot.use_uso_ = false;
                    out_pool_.push_back(std::move(slot));
                }
            }

            auto drainPendingTx() -> bool
            {
                while (!out_dgrams_.empty() && !closed_)
                {
                    auto& dgram = out_dgrams_.front();
                    const std::size_t rem = dgram.len_ - dgram.off_;
                    std::size_t sent_off = 0UZ;
                    const auto res =
                        sender_.sendBatch(udp_sock_, nullptr, 0, dgram.ptr() + dgram.off_, rem,
                                          dgram.seg_ ? dgram.seg_ : rem,
                                          dgram.use_uso_ && dgram.off_ == 0UZ, sent_off);
                    if (res == d::SendResult::would_block)
                    {
                        dgram.off_ += sent_off;
                        return false;
                    }
                    if (res == d::SendResult::error)
                    {
                        failAll(std::make_exception_ptr(
                            Failure(FailureKind::connection_lost, "HTTP/3 UDP send failed")));
                        return false;
                    }
                    auto done = std::move(out_dgrams_.front());
                    out_dgrams_.pop_front();
                    recycleOutSlot(std::move(done));
                }
                return !closed_;
            }

            auto extendConnCredit(std::uint64_t bytes) noexcept -> void
            {
                if (closed_ || !conn_ || bytes == 0ULL)
                    return;
                if (in_rx_burst_)
                    pending_conn_credit_ += bytes;
                else
                    ::ngtcp2_conn_extend_max_offset(conn_, bytes);
            }

            auto extendRxCredit(std::int64_t sid, std::uint64_t bytes) noexcept -> void
            {
                if (closed_ || !conn_ || bytes == 0ULL)
                    return;
                if (!in_rx_burst_)
                {
                    ::ngtcp2_conn_extend_max_stream_offset(conn_, sid, bytes);
                    ::ngtcp2_conn_extend_max_offset(conn_, bytes);
                    return;
                }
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

            auto flushRxCredits() noexcept -> void
            {
                in_rx_burst_ = false;
                current_rx_ts_ = 0;
                if (closed_ || !conn_)
                {
                    pending_conn_credit_ = 0;
                    pending_stream_sid_ = -1;
                    pending_stream_credit_ = 0;
                    pending_stream_credits_.clear();
                    return;
                }
                if (pending_stream_sid_ != -1 && pending_stream_credit_ > 0ULL)
                    ::ngtcp2_conn_extend_max_stream_offset(conn_, pending_stream_sid_,
                                                           pending_stream_credit_);
                pending_stream_sid_ = -1;
                pending_stream_credit_ = 0;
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
                    pending_conn_credit_ = 0;
                }
            }

            auto initH3() -> bool
            {
                if (h3_)
                    return true;
                nghttp3_callbacks cbs{};
                cbs.begin_headers = onH3BeginHeaders;
                cbs.recv_header = onH3RecvHeader;
                cbs.end_headers = onH3EndHeaders;
                cbs.recv_data = onH3RecvData;
                cbs.deferred_consume = onH3DeferredConsume;
                cbs.acked_stream_data = onH3AckedStreamData;
                cbs.end_stream = onH3EndStream;
                cbs.stream_close = onH3StreamClose;
                cbs.stop_sending = onH3StopSending;
                cbs.reset_stream = onH3ResetStream;
                cbs.shutdown = onH3Shutdown;

                nghttp3_settings settings{};
                ::nghttp3_settings_default(&settings);
                settings.qpack_max_dtable_capacity = 4096U;
                settings.qpack_blocked_streams = 100U;
                if (::nghttp3_conn_client_new(&h3_, &cbs, &settings, nullptr, this) != 0 || !h3_)
                    return false;

                std::int64_t ctrl_id = -1;
                std::int64_t qenc_id = -1;
                std::int64_t qdec_id = -1;
                return ::ngtcp2_conn_open_uni_stream(conn_, &ctrl_id, nullptr) == 0 &&
                       ::nghttp3_conn_bind_control_stream(h3_, ctrl_id) == 0 &&
                       ::ngtcp2_conn_open_uni_stream(conn_, &qenc_id, nullptr) == 0 &&
                       ::ngtcp2_conn_open_uni_stream(conn_, &qdec_id, nullptr) == 0 &&
                       ::nghttp3_conn_bind_qpack_streams(h3_, qenc_id, qdec_id) == 0;
            }

            auto progressEgress(ngtcp2_tstamp ts = 0) -> void
            {
                if (closed_ || !conn_)
                    return;
                if (!out_dgrams_.empty() && !drainPendingTx())
                    return;
                if (ts == 0)
                    ts = d::nowNs();
                const std::size_t max_pkt = std::min<std::size_t>(
                    max_udp_payload_, ::ngtcp2_conn_get_max_tx_udp_payload_size(conn_));
                ngtcp2_conn_info ci{};
                ::ngtcp2_conn_get_conn_info(conn_, &ci);
                if (sender_.usoAvailable() && !uso_.latched_ &&
                    total_acked_bytes_ > d::uso_min_acked_bytes)
                {
                    uso_.observe(ci.pkt_lost, static_cast<std::size_t>(ci.cwnd), true);
                }

                const std::size_t quantum =
                    std::max<std::size_t>(max_pkt, ::ngtcp2_conn_get_send_quantum(conn_));
                const std::size_t burst_cap = d::computePacingBurstCap(ci, quantum);
                const bool can_write_stream =
                    h3_ != nullptr && ::ngtcp2_conn_get_max_data_left(conn_) > 0;
                const std::size_t batch_limit =
                    std::min<std::size_t>(d::uso_max_datagram, tx_buf_.size());
                const std::size_t eff_max_uso = std::min<std::size_t>(
                    max_uso_pkts_, batch_limit / std::max<std::size_t>(1UZ, max_pkt));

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
                    const bool use_uso =
                        uso_.canUse(sender_.usoAvailable(), batch_cnt, min_uso_pkts_, eff_max_uso,
                                    batch_off, total_acked_bytes_);
                    std::size_t sent_off = 0UZ;
                    const auto res = sender_.sendBatch(udp_sock_, nullptr, 0, tx_buf_.data(),
                                                       batch_off, batch_seg, use_uso, sent_off);
                    if (res == d::SendResult::would_block)
                    {
                        out_dgrams_.push_back(allocOutSlot(tx_buf_.data() + sent_off,
                                                           batch_off - sent_off, batch_seg,
                                                           use_uso && sent_off == 0UZ));
                        write_signal_.notify();
                        socket_blocked = true;
                        batch_off = 0UZ;
                        batch_seg = 0UZ;
                        batch_cnt = 0UZ;
                        sent_any = true;
                        return false;
                    }
                    if (res == d::SendResult::error)
                    {
                        failAll(std::make_exception_ptr(
                            Failure(FailureKind::connection_lost, "HTTP/3 UDP send failed")));
                        socket_blocked = true;
                        batch_off = 0UZ;
                        batch_seg = 0UZ;
                        batch_cnt = 0UZ;
                        return false;
                    }
                    batch_off = 0UZ;
                    batch_seg = 0UZ;
                    batch_cnt = 0UZ;
                    sent_any = true;
                    return true;
                };

                while (total_sent < burst_cap && !blocked && !socket_blocked && !closed_)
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
                    nghttp3_ssize veccnt = 0;
                    for (;;)
                    {
                        veccnt = 0;
                        sid = -1;
                        fin = 0;
                        if (can_write_stream)
                        {
                            veccnt = ::nghttp3_conn_writev_stream(h3_, &sid, &fin, vecs.data(),
                                                                  vecs.size());
                            if (veccnt < 0)
                            {
                                failAll(std::make_exception_ptr(std::runtime_error(
                                    std::string("HTTP/3 writev error: ") +
                                    ::nghttp3_strerror(static_cast<int>(veccnt)))));
                                return;
                            }
                        }
                        const std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE |
                                                    (fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0U);
                        ngtcp2_ssize ndatalen = -1;
                        const ngtcp2_ssize n = ::ngtcp2_conn_writev_stream(
                            conn_, &path_, nullptr,
                            reinterpret_cast<std::uint8_t*>(tx_buf_.data() + batch_off), max_pkt,
                            &ndatalen, flags, sid, reinterpret_cast<const ngtcp2_vec*>(vecs.data()),
                            static_cast<std::size_t>(veccnt), ts);
                        if (n == 0)
                        {
                            blocked = true;
                            break;
                        }
                        if (n < 0)
                        {
                            if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED)
                            {
                                (void)::nghttp3_conn_block_stream(h3_, sid);
                                continue;
                            }
                            if (n == NGTCP2_ERR_STREAM_NOT_FOUND || n == NGTCP2_ERR_STREAM_SHUT_WR)
                            {
                                (void)::nghttp3_conn_shutdown_stream_write(h3_, sid);
                                continue;
                            }
                            if (n == NGTCP2_ERR_WRITE_MORE)
                            {
                                if (ndatalen >= 0)
                                    (void)::nghttp3_conn_add_write_offset(
                                        h3_, sid, static_cast<std::size_t>(ndatalen));
                                continue;
                            }
                            failAll(std::make_exception_ptr(
                                std::runtime_error(std::string("ngtcp2 write error: ") +
                                                   ::ngtcp2_strerror(static_cast<int>(n)))));
                            return;
                        }
                        if (ndatalen >= 0 && h3_)
                            (void)::nghttp3_conn_add_write_offset(
                                h3_, sid, static_cast<std::size_t>(ndatalen));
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
                if (!socket_blocked && !closed_)
                    (void)flush();
                if (sent_any && conn_)
                    ::ngtcp2_conn_update_pkt_tx_time(conn_, ts);
            }

            auto maybeNotifyTimer(std::chrono::steady_clock::time_point now_tp = {},
                                  ngtcp2_tstamp now_ns = 0) noexcept -> void
            {
                if (closed_ || !conn_)
                    return;
                const ngtcp2_tstamp expiry = ::ngtcp2_conn_get_expiry(conn_);
                if (expiry == std::numeric_limits<ngtcp2_tstamp>::max())
                    return;
                if (now_ns == 0)
                {
                    now_tp = std::chrono::steady_clock::now();
                    now_ns = toNs(now_tp);
                }
                if (expiry <= now_ns)
                {
                    pump_signal_.notify();
                    return;
                }
                const auto next_tp = now_tp + std::chrono::nanoseconds(expiry - now_ns);
                if (next_tp + std::chrono::milliseconds(1) < armed_deadline_)
                    pump_signal_.notify();
            }

            auto processIncomingPacket(const std::byte* data, std::size_t len, ngtcp2_tstamp ts)
                -> bool
            {
                if (closed_ || !conn_ || len == 0UZ)
                    return false;
                ngtcp2_pkt_info pi{};
                const int rv = ::ngtcp2_conn_read_pkt(
                    conn_, &path_, &pi, reinterpret_cast<const std::uint8_t*>(data), len, ts);
                if (rv != 0)
                {
                    if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING)
                    {
                        draining_ = true;
                        failAll(std::make_exception_ptr(Failure(
                            handshake_done_ ? FailureKind::connection_lost
                                            : FailureKind::negotiation,
                            std::string("ngtcp2 connection closed: ") + ::ngtcp2_strerror(rv),
                            rv)));
                    }
                    else if (rv == NGTCP2_ERR_CRYPTO)
                    {
                        ::ngtcp2_ccerr_set_liberr(&last_error_, rv, nullptr, 0U);
                        auto msg = [&]() NO_INLINE
                        { return lastOpenSslError("HTTP/3 QUIC TLS handshake failed"); }();
                        failAll(std::make_exception_ptr(Failure(
                            SSL_get_verify_result(ssl_) == X509_V_OK ? FailureKind::negotiation
                                                                     : FailureKind::certificate,
                            msg, rv)));
                    }
                    else
                    {
                        ::ngtcp2_ccerr_set_liberr(&last_error_, rv, nullptr, 0U);
                        failAll(std::make_exception_ptr(Failure(
                            FailureKind::protocol_error,
                            std::string("ngtcp2 read error: ") + ::ngtcp2_strerror(rv), rv)));
                    }
                    return false;
                }
                return true;
            }

            static auto onQuicRand(std::uint8_t* dest, std::size_t destlen, const ngtcp2_rand_ctx*)
                -> void
            {
                if (destlen > 0UZ && ::RAND_bytes(dest, static_cast<int>(destlen)) != 1)
                    std::memset(dest, 0, destlen);
            }

            static auto onQuicGetNewCid(ngtcp2_conn*, ngtcp2_cid* cid, std::uint8_t* token,
                                        std::size_t cidlen, void*) -> int
            {
                if (::RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1 ||
                    ::RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN) != 1)
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                cid->datalen = cidlen;
                return 0;
            }

            static auto onQuicRecvRxKey(ngtcp2_conn*, ngtcp2_encryption_level level, void* ud)
                -> int
            {
                if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT)
                    return 0;
                return static_cast<Impl*>(ud)->initH3() ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
            }

            static auto onQuicHandshakeCompleted(ngtcp2_conn*, void* ud) -> int
            {
                auto* self = static_cast<Impl*>(ud);
                const unsigned char* alpn = nullptr;
                unsigned int alpn_len = 0U;
                ::SSL_get0_alpn_selected(self->ssl_, &alpn, &alpn_len);
                if (!alpn || alpn_len != 2U || std::memcmp(alpn, "h3", 2U) != 0)
                {
                    self->handshake_error_ = std::make_exception_ptr(
                        Failure(FailureKind::negotiation, "HTTP/3 ALPN negotiation failed"));
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
                if (!self->initH3())
                {
                    self->handshake_error_ = std::make_exception_ptr(
                        std::runtime_error("Failed to initialize HTTP/3 control streams"));
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
                self->session_reused_ = (::SSL_session_reused(self->ssl_) == 1);
                self->handshake_done_ = true;
                self->handshake_signal_.notify();
                return 0;
            }

            static auto onQuicRecvStreamData(ngtcp2_conn*, std::uint32_t flags, std::int64_t sid,
                                             std::uint64_t, const std::uint8_t* data,
                                             std::size_t datalen, void* ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(ud);
                if (!self->h3_)
                {
                    self->extendRxCredit(sid, datalen);
                    return 0;
                }
                const int fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) ? 1 : 0;
                const ngtcp2_tstamp ts = self->current_rx_ts_ ? self->current_rx_ts_ : d::nowNs();
                const nghttp3_ssize n =
                    ::nghttp3_conn_read_stream2(self->h3_, sid, data, datalen, fin, ts);
                if (n < 0)
                {
                    if (auto* st = self->findStream(sid))
                    {
                        if (!st->error_)
                        {
                            st->error_ = std::make_exception_ptr(
                                std::runtime_error(std::string("HTTP/3 stream decode error: ") +
                                                   ::nghttp3_strerror(static_cast<int>(n))));
                        }
                        st->eof_ = true;
                        st->interim_signal_.notify();
                        st->headers_signal_.notify();
                        self->notifyData(*st);
                    }
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
                if (n > 0)
                    self->extendRxCredit(sid, static_cast<std::uint64_t>(n));
                return 0;
            }

            static auto onQuicAckedStreamData(ngtcp2_conn*, std::int64_t sid, std::uint64_t,
                                              std::uint64_t datalen, void* ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(ud);
                self->total_acked_bytes_ += datalen;
                if (self->h3_)
                {
                    const int rv = ::nghttp3_conn_add_ack_offset(self->h3_, sid, datalen);
                    if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND)
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                }
                return 0;
            }

            static auto onQuicStreamClose(ngtcp2_conn* conn, std::uint32_t flags, std::int64_t sid,
                                          std::uint64_t app_error_code, void* ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(ud);
                const std::uint64_t code = (flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET)
                                               ? app_error_code
                                               : h3_no_error;
                if (self->h3_)
                {
                    const int rv = ::nghttp3_conn_close_stream(self->h3_, sid, code);
                    if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND)
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                }
                if (!::ngtcp2_is_bidi_stream(sid) && !::ngtcp2_conn_is_local_stream2(conn, sid))
                    ::ngtcp2_conn_extend_max_streams_uni(conn, 1U);
                return 0;
            }

            static auto onQuicStreamReset(ngtcp2_conn*, std::int64_t sid, std::uint64_t,
                                          std::uint64_t, void* ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(ud);
                if (self->h3_)
                    (void)::nghttp3_conn_shutdown_stream_read(self->h3_, sid);
                if (auto* st = self->findStream(sid))
                {
                    if (!st->error_ && !st->closed_by_caller_)
                        st->error_ = std::make_exception_ptr(
                            Failure(FailureKind::stream_reset, "HTTP/3 peer reset response"));
                    if (st->send_ring_)
                        st->send_ring_->markClosed(self->pending_data_wakes_);
                    st->interim_signal_.notify();
                    st->headers_signal_.notify();
                    self->notifyData(*st);
                }
                return 0;
            }

            static auto onPeerStopSending(ngtcp2_conn*, std::int64_t sid, std::uint64_t, void* ud,
                                          void*) -> int
            {
                // The response (for example a rejection) may still arrive on the read side.
                auto* self = static_cast<Impl*>(ud);
                if (self->h3_)
                    (void)::nghttp3_conn_shutdown_stream_write(self->h3_, sid);
                if (auto* st = self->findStream(sid); st && st->send_ring_)
                    st->send_ring_->markClosed(self->pending_data_wakes_);
                return 0;
            }

            static auto onQuicStreamStopSending(ngtcp2_conn*, std::int64_t sid, std::uint64_t,
                                                void* ud, void*) -> int
            {
                if (auto* self = static_cast<Impl*>(ud); self->h3_)
                    (void)::nghttp3_conn_shutdown_stream_read(self->h3_, sid);
                return 0;
            }

            static auto onQuicExtendMaxStreamData(ngtcp2_conn*, std::int64_t sid, std::uint64_t,
                                                  void* ud, void*) -> int
            {
                if (auto* self = static_cast<Impl*>(ud); self->h3_)
                    (void)::nghttp3_conn_unblock_stream(self->h3_, sid);
                return 0;
            }

            static auto onQuicExtendMaxLocalStreamsBidi(ngtcp2_conn* conn, std::uint64_t, void* ud)
                -> int
            {
                static_cast<Impl*>(ud)->notifyCredit(::ngtcp2_conn_get_streams_bidi_left2(conn));
                return 0;
            }

            static auto onH3BeginHeaders(nghttp3_conn*, std::int64_t sid, void* conn_ud, void*)
                -> int
            {
                if (auto* st = static_cast<Impl*>(conn_ud)->findStream(sid))
                    st->headers_ = {};
                return 0;
            }

            static auto onH3RecvHeader(nghttp3_conn*, std::int64_t sid, std::int32_t,
                                       nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t,
                                       void* conn_ud, void*) -> int
            {
                auto* st = static_cast<Impl*>(conn_ud)->findStream(sid);
                if (!st)
                    return 0;
                const auto nb = ::nghttp3_rcbuf_get_buf(name);
                const auto vb = ::nghttp3_rcbuf_get_buf(value);
                const std::string_view k(reinterpret_cast<const char*>(nb.base), nb.len);
                const std::string_view v(reinterpret_cast<const char*>(vb.base), vb.len);
                if (k == ":status")
                    st->headers_.status_code_ = parseStatus(v);
                else if (!k.empty() && k[0] != ':')
                    st->headers_.headers_.emplace_back(utils::string::toLowerAscii(k),
                                                       std::string(v));
                return 0;
            }

            static auto onH3EndHeaders(nghttp3_conn*, std::int64_t sid, int fin, void* conn_ud,
                                       void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                auto* st = self->findStream(sid);
                if (!st)
                    return 0;
                if (st->headers_.status_code_ >= 100U && st->headers_.status_code_ < 200U)
                {
                    st->interim_status_ = st->headers_.status_code_;
                    st->interim_signal_.notify();
                }
                else if (st->headers_.status_code_ >= 200U)
                {
                    st->headers_done_ = true;
                    st->interim_signal_.notify();
                    st->headers_signal_.notify();
                }
                if (fin != 0)
                {
                    st->eof_ = true;
                    self->notifyData(*st);
                }
                return 0;
            }

            static auto onH3RecvData(nghttp3_conn*, std::int64_t sid, const std::uint8_t* data,
                                     std::size_t datalen, void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                auto* st = self->findStream(sid);
                if (!st || st->closed_by_caller_)
                {
                    self->extendRxCredit(sid, datalen);
                    return 0;
                }
                const auto* raw = reinterpret_cast<const std::byte*>(data);
                std::size_t offset = 0UZ;
                if (!st->direct_out_.empty() && st->pendingSize() == 0UZ &&
                    st->direct_written_ < st->direct_out_.size())
                {
                    const std::size_t take =
                        std::min(datalen, st->direct_out_.size() - st->direct_written_);
                    std::memcpy(st->direct_out_.data() + st->direct_written_, raw, take);
                    st->direct_written_ += take;
                    offset = take;
                }
                if (offset < datalen)
                    st->appendPending(raw + offset, datalen - offset);
                if (st->pendingSize() <= max_stream_pending_bytes)
                {
                    self->extendRxCredit(sid, datalen);
                }
                else
                {
                    if (offset > 0UZ)
                        self->extendRxCredit(sid, offset);
                    st->held_rx_credit_ += (datalen - offset);
                }
                self->notifyData(*st);
                return 0;
            }

            static auto onH3DeferredConsume(nghttp3_conn*, std::int64_t sid, std::size_t consumed,
                                            void* conn_ud, void*) -> int
            {
                static_cast<Impl*>(conn_ud)->extendRxCredit(sid, consumed);
                return 0;
            }

            static auto onH3AckedStreamData(nghttp3_conn*, std::int64_t sid, std::uint64_t datalen,
                                            void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                if (auto* st = self->findStream(sid); st && st->send_ring_)
                {
                    st->send_ring_->acknowledge(static_cast<std::size_t>(datalen),
                                                self->pending_data_wakes_);
                    if (!self->in_rx_burst_)
                        self->flushDataWakes();
                }
                return 0;
            }

            static auto onH3EndStream(nghttp3_conn*, std::int64_t sid, void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                if (auto* st = self->findStream(sid))
                {
                    st->eof_ = true;
                    st->interim_signal_.notify();
                    st->headers_signal_.notify();
                    self->notifyData(*st);
                    if (!self->in_rx_burst_)
                        self->flushDataWakes();
                }
                return 0;
            }

            static auto onH3StreamClose(nghttp3_conn*, std::int64_t sid,
                                        std::uint64_t app_error_code, void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                auto it = self->streams_.find(sid);
                if (it == self->streams_.end())
                    return 0;
                auto st = std::move(it->second);
                self->streams_.erase(it);
                self->untrackStream(sid);
                if (app_error_code != 0U && app_error_code != h3_no_error &&
                    !st->closed_by_caller_ && !st->error_)
                {
                    auto msg = [&]() NO_INLINE
                    {
                        return std::format("HTTP/3 stream closed with error {:#x}", app_error_code);
                    }();
                    st->error_ = std::make_exception_ptr(Failure(FailureKind::stream_reset, msg));
                }
                st->eof_ = true;
                // The stream is already erased from streams_, so return any held credit
                // to the connection window once pending data is at or below the threshold.
                if (st->held_rx_credit_ > 0ULL &&
                    st->pendingSize() <= max_stream_pending_bytes / 2UZ)
                    self->extendConnCredit(std::exchange(st->held_rx_credit_, 0ULL));
                if (st->send_ring_)
                    st->send_ring_->markClosed(self->pending_data_wakes_);
                st->interim_signal_.notify();
                st->headers_signal_.notify();
                self->notifyData(*st);
                if (!self->in_rx_burst_)
                    self->flushDataWakes();
                return 0;
            }

            static auto onH3StopSending(nghttp3_conn*, std::int64_t sid,
                                        std::uint64_t app_error_code, void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                if (self->conn_)
                    (void)::ngtcp2_conn_shutdown_stream_read(self->conn_, 0U, sid, app_error_code);
                return 0;
            }

            static auto onH3ResetStream(nghttp3_conn*, std::int64_t sid,
                                        std::uint64_t app_error_code, void* conn_ud, void*) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                if (self->conn_)
                    (void)::ngtcp2_conn_shutdown_stream_write(self->conn_, 0U, sid, app_error_code);
                if (auto* st = self->findStream(sid))
                {
                    if (!st->closed_by_caller_ && !st->error_)
                    {
                        auto msg = [&]() NO_INLINE
                        {
                            return std::format("HTTP/3 stream reset with error {:#x}",
                                               app_error_code);
                        }();
                        st->error_ =
                            std::make_exception_ptr(Failure(FailureKind::stream_reset, msg));
                    }
                    st->eof_ = true;
                    if (st->send_ring_)
                    {
                        st->send_ring_->markClosed(self->pending_data_wakes_);
                        if (!self->in_rx_burst_)
                            self->flushDataWakes();
                    }
                    st->interim_signal_.notify();
                    st->headers_signal_.notify();
                    self->notifyData(*st);
                }
                return 0;
            }

            static auto onH3Shutdown(nghttp3_conn*, std::int64_t id, void* conn_ud) -> int
            {
                auto* self = static_cast<Impl*>(conn_ud);
                self->goaway_received_ = true;
                self->notifyCredit();
                for (auto it = self->streams_.begin(); it != self->streams_.end();)
                {
                    if (it->first >= id)
                    {
                        if (!it->second->error_ && !it->second->eof_)
                            it->second->error_ = std::make_exception_ptr(Failure(
                                FailureKind::stream_rejected, "HTTP/3 stream rejected by GOAWAY"));
                        it->second->eof_ = true;
                        if (it->second->send_ring_)
                            it->second->send_ring_->markClosed(self->pending_data_wakes_);
                        it->second->interim_signal_.notify();
                        it->second->headers_signal_.notify();
                        self->notifyData(*it->second);
                        auto sid = it->first;
                        asio::post(self->executor_,
                                   [weak = self->owner_, sid]
                                   {
                                       if (auto session = weak.lock())
                                           session->cancelStream(sid);
                                   });
                        ++it;
                    }
                    else
                    {
                        ++it;
                    }
                }
                self->checkDrain();
                return 0;
            }

            static auto runRecvLoop(std::shared_ptr<ClientSession> owner) -> cobalt::task<void>
            {
                auto* self = owner->impl_.get();
                if (self->rx_buf_.empty())
                    self->rx_buf_.resize(d::max_udp_datagram);
                while (!self->closed_)
                {
                    auto [ec, n] = co_await cobalt::as_tuple(
                        self->udp_sock_.async_receive(asio::buffer(self->rx_buf_), cobalt::use_op));
                    if (ec)
                    {
                        if (!self->closed_)
                            self->failAll(std::make_exception_ptr(
                                Failure(FailureKind::connection_lost, ec.message(), ec.value())));
                        break;
                    }
                    if (n == 0UZ)
                        continue;
                    const ngtcp2_tstamp ts = d::nowNs();
                    self->current_rx_ts_ = ts;
                    self->in_rx_burst_ = true;
                    bool ok = self->processIncomingPacket(self->rx_buf_.data(), n, ts);
                    for (std::size_t i = 1UZ; ok && i < d::recv_batch_size && !self->closed_; ++i)
                    {
                        const std::size_t got = d::UdpSender::recvConnectedNonBlocking(
                            self->udp_sock_, self->rx_buf_.data(), self->rx_buf_.size());
                        if (got == 0UZ)
                            break;
                        ok = self->processIncomingPacket(self->rx_buf_.data(), got, ts);
                    }
                    self->flushRxCredits();
                    if (ok && !self->closed_)
                    {
                        const auto end_tp = std::chrono::steady_clock::now();
                        const ngtcp2_tstamp end_ns = toNs(end_tp);
                        self->progressEgress(end_ns);
                        self->maybeNotifyTimer(end_tp, end_ns);
                    }
                    self->flushDataWakes();
                }
            }

            static auto runWriteLoop(std::shared_ptr<ClientSession> owner) -> cobalt::task<void>
            {
                auto* self = owner->impl_.get();
                while (!self->closed_)
                {
                    while (!self->out_dgrams_.empty() && !self->closed_)
                    {
                        if (self->drainPendingTx())
                        {
                            self->progressEgress();
                            self->maybeNotifyTimer();
                            break;
                        }
                        if (self->closed_)
                            co_return;
                        auto [ec] = co_await cobalt::as_tuple(self->udp_sock_.async_wait(
                            asio::ip::udp::socket::wait_write, cobalt::use_op));
                        if (ec && !self->closed_)
                        {
                            self->failAll(std::make_exception_ptr(
                                Failure(FailureKind::connection_lost, ec.message(), ec.value())));
                            co_return;
                        }
                    }
                    if (self->closed_)
                        break;
                    co_await self->write_signal_.wait();
                }
            }

            static auto runTimerLoop(std::shared_ptr<ClientSession> owner) -> cobalt::task<void>
            {
                auto* self = owner->impl_.get();
                while (!self->closed_)
                {
                    const auto now_tp = std::chrono::steady_clock::now();
                    const ngtcp2_tstamp now = toNs(now_tp);
                    const ngtcp2_tstamp expiry = ::ngtcp2_conn_get_expiry(self->conn_);
                    if (expiry <= now)
                    {
                        const int rv = ::ngtcp2_conn_handle_expiry(self->conn_, now);
                        if (rv != 0)
                        {
                            self->failAll(std::make_exception_ptr(Failure(
                                rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT ? FailureKind::handshake_timeout
                                : rv == NGTCP2_ERR_IDLE_CLOSE      ? FailureKind::connection_lost
                                                                   : FailureKind::protocol_error,
                                std::string("ngtcp2 expiry error: ") + ::ngtcp2_strerror(rv), rv)));
                            break;
                        }
                    }
                    self->progressEgress(now);
                    if (self->closed_)
                        break;
                    auto wait_until = std::chrono::steady_clock::time_point::max();
                    const ngtcp2_tstamp next_expiry = ::ngtcp2_conn_get_expiry(self->conn_);
                    if (next_expiry != std::numeric_limits<ngtcp2_tstamp>::max())
                    {
                        const auto cur_tp = std::chrono::steady_clock::now();
                        const ngtcp2_tstamp cur = toNs(cur_tp);
                        if (next_expiry <= cur)
                            continue;
                        wait_until = cur_tp + std::chrono::nanoseconds(next_expiry - cur);
                    }
                    self->armed_deadline_ = wait_until;
                    co_await self->pump_signal_.waitUntil(wait_until);
                }
            }
    };

    ClientStreamHandle::ClientStreamHandle(std::shared_ptr<ClientSession> session,
                                           std::shared_ptr<State> state) noexcept
        : session_(std::move(session)), state_(std::move(state))
    {
    }

    ClientStreamHandle::~ClientStreamHandle() { close(); }

    auto ClientStreamHandle::asyncReadInterim(std::stop_token stop) -> cobalt::promise<unsigned>
    {
        while (state_->interim_status_ == 0U && !state_->headers_done_ && !state_->eof_ &&
               !state_->error_)
            co_await state_->interim_signal_.wait(stop);
        if (state_->interim_status_ != 0U)
            co_return std::exchange(state_->interim_status_, 0U);
        if (state_->headers_done_)
            co_return state_->headers_.status_code_;
        if (state_->error_)
            std::rethrow_exception(state_->error_);
        throw Failure(FailureKind::stream_reset,
                      "HTTP/3 stream closed before response headers arrived");
    }

    auto ClientStreamHandle::asyncReadHeaders(std::stop_token stop)
        -> cobalt::promise<ResponseHeaders>
    {
        while (!state_->headers_done_ && !state_->eof_ && !state_->error_)
            co_await state_->headers_signal_.wait(stop);
        if (state_->headers_done_)
            co_return state_->headers_;
        if (state_->error_)
            std::rethrow_exception(state_->error_);
        throw Failure(FailureKind::stream_reset,
                      "HTTP/3 stream closed before response headers arrived");
    }

    auto ClientStreamHandle::asyncReadData(std::span<std::byte> out, std::stop_token stop)
        -> cobalt::promise<std::size_t>
    {
        if (stop.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
        if (out.empty())
            co_return 0UZ;
        auto release_drained_credit = [&]() noexcept -> void
        {
            if (state_->eof_)
            {
                if (state_->held_rx_credit_ > 0ULL &&
                    state_->pendingSize() <= max_stream_pending_bytes / 2UZ)
                    session_->releaseClosedStreamCredit(
                        std::exchange(state_->held_rx_credit_, 0ULL));
                return;
            }
            session_->onStreamDrained(state_->stream_id_);
        };
        if (const std::size_t drained = state_->drainPending(out); drained > 0UZ)
        {
            release_drained_credit();
            co_return drained;
        }
        if (state_->error_)
            std::rethrow_exception(state_->error_);
        if (state_->eof_)
        {
            release_drained_credit();
            co_return 0UZ;
        }

        struct DirectGuard
        {
                State* st_;
                ~DirectGuard() noexcept { st_->direct_out_ = {}; }
        };
        state_->direct_out_ = out;
        state_->direct_written_ = 0UZ;
        DirectGuard guard{state_.get()};

        std::weak_ptr<State> weak_state = state_;
        std::stop_callback stop_cb(stop,
                                   [ex = session_->impl_->executor_, weak_state]
                                   {
                                       asio::post(ex,
                                                  [weak_state]
                                                  {
                                                      if (auto st = weak_state.lock())
                                                          st->data_signal_.abortNow();
                                                  });
                                   });

        while (state_->direct_written_ == 0UZ && state_->pendingSize() == 0UZ && !state_->eof_ &&
               !state_->error_)
        {
            auto [wait_ec] = co_await cobalt::as_tuple(DataWaitOp{state_->data_signal_});
            if (wait_ec)
            {
                state_->data_signal_.reset();
                throw boost::system::system_error(wait_ec);
            }
        }

        if (state_->direct_written_ > 0UZ)
        {
            const std::size_t got = state_->direct_written_;
            state_->direct_written_ = 0UZ;
            release_drained_credit();
            co_return got;
        }
        if (const std::size_t drained = state_->drainPending(out); drained > 0UZ)
        {
            release_drained_credit();
            co_return drained;
        }
        if (state_->error_)
            std::rethrow_exception(state_->error_);
        release_drained_credit();
        co_return 0UZ;
    }

    auto ClientStreamHandle::asyncWriteData(std::span<const std::byte> data, bool eof,
                                            std::stop_token stop) -> cobalt::promise<void>
    {
        if (!session_ || !session_->impl_ || !state_->send_ring_)
            throw std::runtime_error("HTTP/3 stream is not opened for streaming writes");
        auto* impl = session_->impl_.get();
        auto ring = state_->send_ring_;
        std::stop_callback stop_cb(
            stop, [ex = impl->executor_, ring]
            { asio::post(ex, [ring] { ring->producer_signal_.abortNow(); }); });
        std::size_t pos = 0UZ;
        while (pos < data.size())
        {
            if (stop.stop_requested())
                throw boost::system::system_error(asio::error::operation_aborted);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
            if (impl->closed_ || state_->closed_by_caller_ || ring->closed())
                throw Failure(FailureKind::stream_reset, "HTTP/3 stream closed during write");
            auto span = ring->writeSpan();
            if (span.empty())
            {
                auto [wait_ec] = co_await cobalt::as_tuple(DataWaitOp{ring->producer_signal_});
                if (wait_ec)
                {
                    ring->producer_signal_.reset();
                    throw boost::system::system_error(wait_ec);
                }
                continue;
            }
            const std::size_t take = std::min(span.size(), data.size() - pos);
            std::memcpy(span.data(), data.data() + pos, take);
            pos += take;
            const bool done = eof && pos == data.size();
            ring->commitWrite(take, done);
            if (!impl->closed_ && impl->h3_)
            {
                (void)::nghttp3_conn_resume_stream(impl->h3_, state_->stream_id_);
                impl->progressEgress();
                impl->maybeNotifyTimer();
            }
        }
        if (eof && !ring->eof())
        {
            ring->markEof();
            if (!impl->closed_ && impl->h3_)
            {
                (void)::nghttp3_conn_resume_stream(impl->h3_, state_->stream_id_);
                impl->progressEgress();
                impl->maybeNotifyTimer();
            }
        }
    }

    auto ClientStreamHandle::submitTrailers(
        std::span<const std::pair<std::string, std::string>> trailers) -> void
    {
        if (!session_ || !session_->impl_ || session_->impl_->closed_ || !session_->impl_->h3_ ||
            state_->trailers_submitted_)
            return;
        auto* impl = session_->impl_.get();
        std::vector<nghttp3_nv> nva;
        nva.reserve(trailers.size());
        for (const auto& [k, v] : trailers)
            nva.push_back(d::makeNv(k, v));
        state_->trailers_submitted_ = true;
        const int rc =
            ::nghttp3_conn_submit_trailers(impl->h3_, state_->stream_id_, nva.data(), nva.size());
        if (rc != 0)
            throw std::runtime_error(std::string("Failed to submit HTTP/3 trailers: ") +
                                     ::nghttp3_strerror(rc));
        (void)::nghttp3_conn_resume_stream(impl->h3_, state_->stream_id_);
        impl->progressEgress();
        impl->maybeNotifyTimer();
    }

    auto ClientStreamHandle::eof() const noexcept -> bool
    {
        return state_->eof_ && state_->pendingSize() == 0UZ;
    }

    auto ClientStreamHandle::close() noexcept -> void
    {
        if (state_ && !state_->closed_by_caller_)
        {
            state_->closed_by_caller_ = true;
            if (session_)
            {
                if (!state_->eof_)
                    session_->cancelStream(state_->stream_id_);
                else if (state_->held_rx_credit_ > 0ULL)
                    session_->releaseClosedStreamCredit(
                        std::exchange(state_->held_rx_credit_, 0ULL));
            }
        }
    }

    auto ClientSession::connect(asio::any_io_executor ex, const asio::ip::udp::endpoint& peer,
                                std::string_view sni_host, const ClientTlsOptions& tls_opts,
                                std::chrono::milliseconds timeout, std::stop_token stop,
                                std::size_t max_udp_payload, std::string_view uso_mode)
        -> cobalt::promise<std::shared_ptr<ClientSession>>
    {
        if (stop.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
        auto impl = std::make_unique<Impl>(std::move(ex), peer, sni_host, tls_opts, timeout,
                                           max_udp_payload, uso_mode);
        std::shared_ptr<ClientSession> session(new ClientSession(std::move(impl)));
        auto* self = session->impl_.get();
        self->owner_ = session;

        self->progressEgress();
        cobalt::spawn(self->executor_, Impl::runRecvLoop(session),
                      [](std::exception_ptr) noexcept {});
        cobalt::spawn(self->executor_, Impl::runWriteLoop(session),
                      [](std::exception_ptr) noexcept {});
        cobalt::spawn(self->executor_, Impl::runTimerLoop(session),
                      [](std::exception_ptr) noexcept {});

        const auto deadline = timeout.count() > 0 ? (std::chrono::steady_clock::now() + timeout)
                                                  : std::chrono::steady_clock::time_point::max();
        try
        {
            while (!self->handshake_done_ && !self->closed_ && !self->handshake_error_)
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    session->close();
                    throw Failure(FailureKind::handshake_timeout,
                                  "HTTP/3 QUIC handshake timed out");
                }
                co_await self->handshake_signal_.waitUntil(deadline, stop);
            }
        }
        catch (...)
        {
            session->close();
            throw;
        }
        if (self->handshake_done_ && !self->closed_)
            co_return session;
        auto err = self->handshake_error_;
        session->close();
        if (err)
            std::rethrow_exception(err);
        throw std::runtime_error("HTTP/3 connection closed during handshake");
    }

    ClientSession::ClientSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    ClientSession::~ClientSession() = default;

    auto ClientSession::isAlive() const noexcept -> bool
    {
        return impl_ && !impl_->closed_ && impl_->handshake_done_ && impl_->h3_ != nullptr;
    }

    auto ClientSession::accepting() const noexcept -> bool
    {
        return isAlive() && !impl_->retiring_ && !impl_->goaway_received_;
    }

    void ClientSession::retire() noexcept
    {
        impl_->retiring_ = true;
        impl_->notifyCredit();
        impl_->checkDrain();
    }

    auto ClientSession::waitForDrain(std::stop_token stop) -> cobalt::promise<void>
    {
        if (!isAlive())
            co_return;
        auto timer = std::make_shared<asio::steady_timer>(impl_->executor_,
                                                          asio::steady_timer::time_point::max());
        impl_->drain_waiters_.push_back(timer);
        boost::scope::scope_exit remove([&] { std::erase(impl_->drain_waiters_, timer); });
        std::stop_callback cancel(stop, [timer, ex = impl_->executor_]
                                  { asio::post(ex, [timer] { timer->cancel(); }); });
        if (!stop.stop_requested())
            co_await cobalt::as_tuple(timer->async_wait(cobalt::use_op));
        if (stop.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
    }

    auto ClientSession::canAcceptNewStream() const noexcept -> bool
    {
        return accepting() && ::ngtcp2_conn_get_streams_bidi_left2(impl_->conn_) != 0;
    }

    auto ClientSession::waitForStreamCredit(std::stop_token stop) -> cobalt::promise<void>
    {
        while (accepting() && !canAcceptNewStream())
        {
            auto timer = std::make_shared<asio::steady_timer>(
                impl_->executor_, asio::steady_timer::time_point::max());
            impl_->credit_waiters_.push_back(timer);
            boost::scope::scope_exit remove(
                [&]
                {
                    std::erase(impl_->credit_waiters_, timer);
                    if (stop.stop_requested() && canAcceptNewStream())
                        impl_->notifyCredit(1);
                });
            std::stop_callback cancel(stop, [timer, ex = impl_->executor_]
                                      { asio::post(ex, [timer] { timer->cancel(); }); });
            if (!stop.stop_requested())
                co_await cobalt::as_tuple(timer->async_wait(cobalt::use_op));
            if (stop.stop_requested())
                throw boost::system::system_error(asio::error::operation_aborted);
        }
        if (stop.stop_requested())
            throw boost::system::system_error(asio::error::operation_aborted);
    }

    auto ClientSession::sessionReused() const noexcept -> bool
    {
        return impl_ && impl_->session_reused_;
    }

    auto ClientSession::stats() const noexcept -> ConnectionStats
    {
        if (!impl_)
            return {};
        return impl_->snapshotStats();
    }

    auto
    ClientSession::openStreamingStream(std::string_view method, std::string_view authority,
                                       std::string_view path,
                                       std::span<const std::pair<std::string, std::string>> headers,
                                       bool expect_trailers) -> std::shared_ptr<ClientStreamHandle>
    {
        if (!canAcceptNewStream())
            throw Failure(FailureKind::stream_rejected, "HTTP/3 session cannot accept new stream",
                          accepting() ? NGTCP2_ERR_STREAM_ID_BLOCKED : 0);
        std::int64_t sid = -1;
        if (const int rc = ::ngtcp2_conn_open_bidi_stream(impl_->conn_, &sid, nullptr); rc != 0)
            throw Failure(
                rc == NGTCP2_ERR_STREAM_ID_BLOCKED ? FailureKind::stream_rejected
                                                   : FailureKind::protocol_error,
                std::string("Failed to open HTTP/3 request stream: ") + ::ngtcp2_strerror(rc), rc);

        std::vector<nghttp3_nv> nva;
        nva.reserve(4UZ + headers.size());
        nva.push_back(d::makeNv(":method", method));
        nva.push_back(d::makeNv(":scheme", "https"));
        nva.push_back(d::makeNv(":authority", authority));
        nva.push_back(d::makeNv(":path", path));
        for (const auto& [name, value] : headers)
            nva.push_back(d::makeNv(name, value));

        auto state = std::make_shared<ClientStreamHandle::State>(impl_->executor_);
        state->stream_id_ = sid;
        state->send_ring_ =
            std::make_shared<d::StreamSendRing>(d::StreamSendRing::default_capacity);
        state->has_pending_trailers_ = expect_trailers;
        impl_->streams_.emplace(sid, state);
        impl_->trackSingleStream(sid, state.get());

        nghttp3_data_reader dr{};
        dr.read_data = [](nghttp3_conn*, std::int64_t, nghttp3_vec* vec, std::size_t veccnt,
                          std::uint32_t* pflags, void*, void* sud) -> nghttp3_ssize
        {
            auto* st = static_cast<ClientStreamHandle::State*>(sud);
            if (!st->send_ring_ || st->send_ring_->closed())
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            std::array<nghttp3_vec, 2> tmp{};
            const auto [count, is_eof] = st->send_ring_->takeReadable(tmp);
            if (count == 0UZ)
            {
                if (is_eof)
                {
                    *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    if (st->has_pending_trailers_)
                        *pflags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
                    return 0;
                }
                return NGHTTP3_ERR_WOULDBLOCK;
            }
            const std::size_t out_n = std::min(count, veccnt);
            for (std::size_t i = 0UZ; i < out_n; ++i)
                vec[i] = tmp[i];
            if (is_eof)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                if (st->has_pending_trailers_)
                    *pflags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
            }
            return static_cast<nghttp3_ssize>(out_n);
        };

        const int rc = ::nghttp3_conn_submit_request(impl_->h3_, sid, nva.data(), nva.size(), &dr,
                                                     state.get());
        if (rc != 0)
        {
            impl_->streams_.erase(sid);
            impl_->untrackStream(sid);
            (void)::ngtcp2_conn_shutdown_stream(impl_->conn_, 0U, sid, h3_request_cancelled);
            throw std::runtime_error(std::string("Failed to submit HTTP/3 request: ") +
                                     ::nghttp3_strerror(rc));
        }
        impl_->progressEgress();
        impl_->maybeNotifyTimer();
        return std::make_shared<ClientStreamHandle>(shared_from_this(), std::move(state));
    }

    auto ClientSession::openStream(std::string_view method, std::string_view authority,
                                   std::string_view path,
                                   std::span<const std::pair<std::string, std::string>> headers,
                                   std::string body) -> std::shared_ptr<ClientStreamHandle>
    {
        if (!canAcceptNewStream())
            throw Failure(FailureKind::stream_rejected, "HTTP/3 session cannot accept new stream",
                          accepting() ? NGTCP2_ERR_STREAM_ID_BLOCKED : 0);
        std::int64_t sid = -1;
        if (const int rc = ::ngtcp2_conn_open_bidi_stream(impl_->conn_, &sid, nullptr); rc != 0)
            throw Failure(
                rc == NGTCP2_ERR_STREAM_ID_BLOCKED ? FailureKind::stream_rejected
                                                   : FailureKind::protocol_error,
                std::string("Failed to open HTTP/3 request stream: ") + ::ngtcp2_strerror(rc), rc);

        bool has_content_length = false;
        std::vector<nghttp3_nv> nva;
        nva.reserve(5UZ + headers.size());
        nva.push_back(d::makeNv(":method", method));
        nva.push_back(d::makeNv(":scheme", "https"));
        nva.push_back(d::makeNv(":authority", authority));
        nva.push_back(d::makeNv(":path", path));
        for (const auto& [name, value] : headers)
        {
            if (utils::string::iequalsAscii(name, "content-length"))
                has_content_length = true;
            nva.push_back(d::makeNv(name, value));
        }

        std::string body_len_str;
        if (!body.empty() && !has_content_length)
        {
            body_len_str = std::to_string(body.size());
            nva.push_back(d::makeNv("content-length", body_len_str));
        }

        auto state = std::make_shared<ClientStreamHandle::State>(impl_->executor_);
        state->stream_id_ = sid;
        state->request_body_ = std::move(body);
        impl_->streams_.emplace(sid, state);
        impl_->trackSingleStream(sid, state.get());

        nghttp3_data_reader dr{};
        nghttp3_data_reader* dr_ptr = nullptr;
        if (!state->request_body_.empty())
        {
            dr.read_data = [](nghttp3_conn*, std::int64_t, nghttp3_vec* vec, std::size_t,
                              std::uint32_t* pflags, void*, void* sud) -> nghttp3_ssize
            {
                auto* st = static_cast<ClientStreamHandle::State*>(sud);
                const std::size_t rem = st->request_body_.size() - st->request_body_off_;
                if (rem == 0UZ)
                {
                    *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    return 0;
                }
                vec[0].base = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(
                    st->request_body_.data() + st->request_body_off_));
                vec[0].len = rem;
                st->request_body_off_ += rem;
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 1;
            };
            dr_ptr = &dr;
        }

        const int rc = ::nghttp3_conn_submit_request(impl_->h3_, sid, nva.data(), nva.size(),
                                                     dr_ptr, state.get());
        if (rc != 0)
        {
            impl_->streams_.erase(sid);
            impl_->untrackStream(sid);
            (void)::ngtcp2_conn_shutdown_stream(impl_->conn_, 0U, sid, h3_request_cancelled);
            throw std::runtime_error(std::string("Failed to submit HTTP/3 request: ") +
                                     ::nghttp3_strerror(rc));
        }
        impl_->progressEgress();
        impl_->maybeNotifyTimer();
        return std::make_shared<ClientStreamHandle>(shared_from_this(), std::move(state));
    }

    auto ClientSession::onStreamDrained(std::int64_t sid) noexcept -> void
    {
        if (!impl_ || impl_->closed_)
            return;
        if (auto* st = impl_->findStream(sid))
        {
            if (st->held_rx_credit_ > 0ULL && st->pendingSize() <= max_stream_pending_bytes / 2UZ)
            {
                const std::uint64_t credit = st->held_rx_credit_;
                st->held_rx_credit_ = 0ULL;
                impl_->extendRxCredit(sid, credit);
                impl_->progressEgress();
                impl_->maybeNotifyTimer();
            }
        }
    }

    auto ClientSession::releaseClosedStreamCredit(std::uint64_t credit) noexcept -> void
    {
        if (!impl_ || impl_->closed_ || !impl_->conn_ || credit == 0ULL)
            return;
        if (impl_->in_rx_burst_)
            impl_->pending_conn_credit_ += credit;
        else
            ::ngtcp2_conn_extend_max_offset(impl_->conn_, credit);
        impl_->progressEgress();
        impl_->maybeNotifyTimer();
    }

    auto ClientSession::cancelStream(std::int64_t sid) noexcept -> void
    {
        auto it = impl_->streams_.find(sid);
        if (it == impl_->streams_.end())
            return;
        auto st = std::move(it->second);
        impl_->streams_.erase(it);
        impl_->untrackStream(sid);
        if (!impl_->closed_)
        {
            if (st->held_rx_credit_ > 0ULL)
            {
                impl_->extendRxCredit(sid, st->held_rx_credit_);
                st->held_rx_credit_ = 0ULL;
            }
            if (impl_->conn_)
                (void)::ngtcp2_conn_shutdown_stream(impl_->conn_, 0U, sid, h3_request_cancelled);
            if (impl_->h3_)
                (void)::nghttp3_conn_shutdown_stream_write(impl_->h3_, sid);
            impl_->progressEgress();
            impl_->maybeNotifyTimer();
        }
        st->eof_ = true;
        if (st->send_ring_)
            st->send_ring_->markClosed(impl_->pending_data_wakes_);
        st->interim_signal_.notify();
        st->headers_signal_.notify();
        impl_->notifyData(*st);
        impl_->flushDataWakes();
    }

    auto ClientSession::close() noexcept -> void
    {
        if (impl_ && !impl_->closed_)
        {
            impl_->sendConnectionCloseBestEffort();
            impl_->failAll(std::make_exception_ptr(std::runtime_error("HTTP/3 session closed")));
        }
    }
} // namespace netdisk::core::http3
