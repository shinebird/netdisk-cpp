#pragma once

#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

namespace netdisk::service::http
{
    // Temporarily borrows an already-handshaked ClientTLS::Stream's SSL* and socket reference
    // with a caller-sized BIO pair, keeping TransferConnection's stop_token callback and
    // ConnectionPool compatibility intact. Always restore() before returning the stream to a pool.
    class DirectTlsLease
    {
            using tcp = boost::asio::ip::tcp;
            using ReadResult = std::pair<boost::system::error_code, std::size_t>;

            tcp::socket& socket_;
            SSL* ssl_{nullptr};
            BIO* old_rbio_{nullptr};
            BIO* old_wbio_{nullptr};
            BIO* ext_bio_{nullptr};
            long old_mode_{0};
            bool eof_{false};
            bool restored_{false};
            boost::system::error_code pending_error_;

            DirectTlsLease(tcp::socket& socket, SSL* ssl, BIO* old_rbio, BIO* old_wbio,
                           BIO* ext_bio, long old_mode) noexcept
                : socket_(socket), ssl_(ssl), old_rbio_(old_rbio), old_wbio_(old_wbio),
                  ext_bio_(ext_bio), old_mode_(old_mode)
            {
            }

            static auto mapSslError(int ssl_err, int sys_err) noexcept -> boost::system::error_code
            {
                namespace asio = boost::asio;
                if (ssl_err == SSL_ERROR_SSL)
                    return {sys_err, asio::error::get_ssl_category()};
                if (ssl_err == SSL_ERROR_SYSCALL)
                    return sys_err == 0 ? boost::system::error_code(
                                              asio::ssl::error::unspecified_system_error)
                                        : boost::system::error_code(
                                              sys_err, asio::error::get_ssl_category());
                return asio::ssl::error::unexpected_result;
            }

            auto mapReadEof() noexcept -> boost::system::error_code
            {
                namespace asio = boost::asio;
                if (::BIO_ctrl_pending(ext_bio_) > 0U || ::BIO_ctrl_wpending(ext_bio_) > 0U ||
                    (::SSL_get_shutdown(ssl_) & SSL_RECEIVED_SHUTDOWN) == 0)
                    return asio::ssl::error::stream_truncated;
                eof_ = true;
                return asio::error::eof;
            }

            auto drainBuffered(char* dst, std::size_t cap, std::size_t& total,
                               boost::system::error_code& out_ec, bool& need_flush) noexcept -> void
            {
                namespace asio = boost::asio;
                need_flush = false;
                out_ec = {};
                while (total < cap)
                {
                    ::ERR_clear_error();
                    std::size_t got = 0;
                    const int rc = ::SSL_read_ex(ssl_, dst + total, cap - total, &got);
                    const int ssl_err = ::SSL_get_error(ssl_, rc);
                    const auto sys_err = static_cast<int>(::ERR_get_error());
                    if (rc == 1 && got > 0U)
                        total += got;
                    if (::BIO_ctrl_pending(ext_bio_) > 0U)
                    {
                        need_flush = true;
                        return;
                    }
                    if (rc == 1)
                        continue;
                    if (ssl_err == SSL_ERROR_WANT_WRITE)
                    {
                        need_flush = true;
                        return;
                    }
                    if (ssl_err == SSL_ERROR_WANT_READ)
                        return;
                    if (ssl_err == SSL_ERROR_ZERO_RETURN)
                    {
                        eof_ = true;
                        if (total == 0U)
                            out_ec = asio::error::eof;
                        return;
                    }
                    const auto err_code = mapSslError(ssl_err, sys_err);
                    if (total > 0U)
                        pending_error_ = err_code;
                    else
                        out_ec = err_code;
                    return;
                }
            }

            auto flushOutput() -> boost::cobalt::task<boost::system::error_code>
            {
                namespace asio = boost::asio;
                namespace cobalt = boost::cobalt;
                while (::BIO_ctrl_pending(ext_bio_) > 0U)
                {
                    char* src = nullptr;
                    const int avail = ::BIO_nread0(ext_bio_, &src);
                    if (avail <= 0 || !src)
                        break;
                    auto [ec, n] = co_await asio::async_write(
                        socket_, asio::buffer(src, static_cast<std::size_t>(avail)),
                        asio::as_tuple(cobalt::use_op));
                    if (n > 0U)
                        ::BIO_nread(ext_bio_, &src, static_cast<int>(n));
                    if (ec)
                        co_return ec;
                }
                co_return boost::system::error_code{};
            }

            auto readSlow(char* dst, std::size_t cap, std::size_t total)
                -> boost::cobalt::task<ReadResult>
            {
                namespace asio = boost::asio;
                namespace cobalt = boost::cobalt;
                while (total < cap)
                {
                    if (::BIO_ctrl_pending(ext_bio_) > 0U)
                    {
                        const auto fec = co_await flushOutput();
                        if (fec)
                        {
                            if (total > 0U)
                            {
                                pending_error_ = fec;
                                co_return ReadResult{boost::system::error_code{}, total};
                            }
                            co_return ReadResult{fec, 0UZ};
                        }
                    }
                    boost::system::error_code out_ec;
                    bool need_flush = false;
                    drainBuffered(dst, cap, total, out_ec, need_flush);
                    if (need_flush)
                        continue;
                    if (out_ec)
                    {
                        if (total > 0U)
                        {
                            pending_error_ = out_ec;
                            co_return ReadResult{boost::system::error_code{}, total};
                        }
                        co_return ReadResult{out_ec, 0UZ};
                    }
                    if (total > 0U)
                        co_return ReadResult{boost::system::error_code{}, total};
                    char* bio_dst = nullptr;
                    const int space = ::BIO_nwrite0(ext_bio_, &bio_dst);
                    if (space <= 0 || !bio_dst)
                        co_return ReadResult{
                            boost::system::error_code(asio::error::no_buffer_space), 0UZ};
                    auto [rec, n] = co_await socket_.async_read_some(
                        asio::buffer(bio_dst, static_cast<std::size_t>(space)),
                        asio::as_tuple(cobalt::use_op));
                    if (n > 0U)
                        ::BIO_nwrite(ext_bio_, &bio_dst, static_cast<int>(n));
                    if (rec)
                        co_return ReadResult{rec == asio::error::eof ? mapReadEof() : rec, 0UZ};
                }
                co_return ReadResult{boost::system::error_code{}, total};
            }

            // Callback-driven socket read loop avoiding per-read coroutine frame allocations.
            struct ReadExactOp : boost::cobalt::op<ReadResult>
            {
                    DirectTlsLease* self_;
                    char* dst_;
                    std::size_t want_;
                    std::size_t done_{0};

                    ReadExactOp(DirectTlsLease* self, char* dst, std::size_t want, std::size_t done)
                        : self_(self), dst_(dst), want_(want), done_(done)
                    {
                    }

                    void initiate(boost::cobalt::completion_handler<ReadResult> h) override
                    {
                        issue(self_, dst_, want_, done_, std::move(h));
                    }

                    static void issue(DirectTlsLease* self, char* dst, std::size_t want,
                                      std::size_t done,
                                      boost::cobalt::completion_handler<ReadResult> h)
                    {
                        namespace asio = boost::asio;
                        char* bio_dst = nullptr;
                        const int space = ::BIO_nwrite0(self->ext_bio_, &bio_dst);
                        if (space <= 0 || !bio_dst)
                        {
                            std::move(h)(ReadResult{asio::error::no_buffer_space, done});
                            return;
                        }
                        self->socket_.async_read_some(
                            asio::buffer(bio_dst, static_cast<std::size_t>(space)),
                            [self, dst, want, done, bio_dst, h = std::move(h)](
                                const boost::system::error_code& read_ec, std::size_t n) mutable
                            {
                                if (n > 0U)
                                {
                                    char* cur = bio_dst;
                                    ::BIO_nwrite(self->ext_bio_, &cur, static_cast<int>(n));
                                }
                                if (read_ec)
                                {
                                    const auto mapped =
                                        read_ec == asio::error::eof ? self->mapReadEof() : read_ec;
                                    std::move(h)(ReadResult{mapped, done});
                                    return;
                                }
                                boost::system::error_code out_ec;
                                bool need_flush = false;
                                self->drainBuffered(dst, want, done, out_ec, need_flush);
                                if (need_flush)
                                {
                                    // Rare TLS 1.3 KeyUpdate / NewSessionTicket reply path.
                                    std::move(h)(ReadResult{asio::error::try_again, done});
                                    return;
                                }
                                if (done == want || out_ec)
                                {
                                    std::move(h)(ReadResult{out_ec, done});
                                    return;
                                }
                                issue(self, dst, want, done, std::move(h));
                            });
                    }
            };

        public:
            DirectTlsLease(DirectTlsLease&& other) noexcept
                : socket_(other.socket_), ssl_(std::exchange(other.ssl_, nullptr)),
                  old_rbio_(std::exchange(other.old_rbio_, nullptr)),
                  old_wbio_(std::exchange(other.old_wbio_, nullptr)),
                  ext_bio_(std::exchange(other.ext_bio_, nullptr)), old_mode_(other.old_mode_),
                  eof_(other.eof_), restored_(std::exchange(other.restored_, true)),
                  pending_error_(other.pending_error_)
            {
            }

            DirectTlsLease(const DirectTlsLease&) = delete;
            auto operator=(const DirectTlsLease&) -> DirectTlsLease& = delete;
            auto operator=(DirectTlsLease&&) -> DirectTlsLease& = delete;

            ~DirectTlsLease() { (void)restore(); }

            static auto tryAcquire(utils::ssl::ClientTLS::Stream& stream,
                                   std::size_t input_size = 256UZ * 1024,
                                   std::size_t output_size = 17UZ * 1024)
                -> std::optional<DirectTlsLease>
            {
                SSL* ssl = stream.native_handle();
                if (!ssl || ::SSL_pending(ssl) != 0)
                    return std::nullopt;
                BIO* old_rbio = ::SSL_get_rbio(ssl);
                BIO* old_wbio = ::SSL_get_wbio(ssl);
                if (!old_rbio || !old_wbio || ::BIO_ctrl_pending(old_rbio) != 0 ||
                    ::BIO_ctrl_pending(old_wbio) != 0)
                    return std::nullopt;

                BIO* int_bio = nullptr;
                BIO* ext_bio = nullptr;
                if (::BIO_new_bio_pair(&int_bio, output_size, &ext_bio, input_size) != 1)
                    return std::nullopt;

                // OpenSSL's SSL_set_bio consumes only one reference when rbio == wbio.
                ::BIO_up_ref(old_rbio);
                if (old_wbio != old_rbio)
                    ::BIO_up_ref(old_wbio);

                const long old_mode = ::SSL_get_mode(ssl);
                ::SSL_set_bio(ssl, int_bio, int_bio);
                ::SSL_set_mode(ssl,
                               SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
                return DirectTlsLease(stream.next_layer(), ssl, old_rbio, old_wbio, ext_bio,
                                      old_mode);
            }

            auto isClean() const noexcept -> bool
            {
                return !restored_ && !eof_ && !pending_error_ && ::SSL_pending(ssl_) == 0 &&
                       ::BIO_ctrl_pending(ext_bio_) == 0 && ::BIO_ctrl_wpending(ext_bio_) == 0;
            }

            auto restore() noexcept -> bool
            {
                if (restored_)
                    return false;
                restored_ = true;
                const bool clean = !eof_ && !pending_error_ && ::SSL_pending(ssl_) == 0 &&
                                   ::BIO_ctrl_pending(ext_bio_) == 0 &&
                                   ::BIO_ctrl_wpending(ext_bio_) == 0;
                ::SSL_set_bio(ssl_, old_rbio_, old_wbio_);
                old_rbio_ = nullptr;
                old_wbio_ = nullptr;
                const long current_mode = ::SSL_get_mode(ssl_);
                ::SSL_clear_mode(ssl_, current_mode & ~old_mode_);
                ::SSL_set_mode(ssl_, old_mode_);
                ::BIO_free(ext_bio_);
                ext_bio_ = nullptr;
                return clean;
            }

            auto readExact(void* dst_ptr, std::size_t want) -> boost::cobalt::task<ReadResult>
            {
                namespace asio = boost::asio;
                auto* dst = static_cast<char*>(dst_ptr);
                if (want == 0U)
                    co_return ReadResult{boost::system::error_code{}, 0UZ};
                if (pending_error_)
                    co_return ReadResult{std::exchange(pending_error_, {}), 0UZ};
                if (eof_)
                    co_return ReadResult{boost::system::error_code(asio::error::eof), 0UZ};

                std::size_t done = 0;
                if (::BIO_ctrl_pending(ext_bio_) == 0U)
                {
                    boost::system::error_code ec;
                    bool need_flush = false;
                    drainBuffered(dst, want, done, ec, need_flush);
                    if (need_flush)
                        co_return co_await readSlow(dst, want, done);
                    if (done == want || ec)
                        co_return ReadResult{ec, done};
                }
                else
                {
                    co_return co_await readSlow(dst, want, 0);
                }

                auto [ec, total] = co_await ReadExactOp{this, dst, want, done};
                if (ec == asio::error::try_again)
                    co_return co_await readSlow(dst, want, total);
                co_return ReadResult{ec, total};
            }

            auto readSome(void* dst_ptr, std::size_t cap) -> boost::cobalt::task<ReadResult>
            {
                namespace asio = boost::asio;
                auto* dst = static_cast<char*>(dst_ptr);
                if (cap == 0U)
                    co_return ReadResult{boost::system::error_code{}, 0UZ};
                if (pending_error_)
                    co_return ReadResult{std::exchange(pending_error_, {}), 0UZ};
                if (eof_)
                    co_return ReadResult{boost::system::error_code(asio::error::eof), 0UZ};
                std::size_t total = 0;
                if (::BIO_ctrl_pending(ext_bio_) > 0U)
                    co_return co_await readSlow(dst, cap, 0);
                boost::system::error_code ec;
                bool need_flush = false;
                drainBuffered(dst, cap, total, ec, need_flush);
                if (need_flush)
                    co_return co_await readSlow(dst, cap, total);
                if (total > 0U || ec)
                    co_return ReadResult{ec, total};
                co_return co_await readSlow(dst, cap, 0);
            }

            auto writeAll(const void* src_ptr, std::size_t len) -> boost::cobalt::task<void>
            {
                namespace asio = boost::asio;
                namespace cobalt = boost::cobalt;
                const auto* src = static_cast<const char*>(src_ptr);
                std::size_t done = 0;
                while (done < len)
                {
                    ::ERR_clear_error();
                    std::size_t written = 0;
                    const int rc = ::SSL_write_ex(ssl_, src + done, len - done, &written);
                    const int ssl_err = ::SSL_get_error(ssl_, rc);
                    const auto sys_err = static_cast<int>(::ERR_get_error());
                    if (::BIO_ctrl_pending(ext_bio_) > 0U)
                    {
                        const auto fec = co_await flushOutput();
                        if (fec)
                            throw boost::system::system_error(fec);
                    }
                    if (rc == 1 && written > 0U)
                    {
                        done += written;
                        continue;
                    }
                    if (ssl_err == SSL_ERROR_WANT_WRITE)
                        continue;
                    if (ssl_err == SSL_ERROR_WANT_READ)
                    {
                        char* bio_dst = nullptr;
                        const int space = ::BIO_nwrite0(ext_bio_, &bio_dst);
                        if (space <= 0 || !bio_dst)
                            throw boost::system::system_error(asio::error::no_buffer_space);
                        auto [rec, n] = co_await socket_.async_read_some(
                            asio::buffer(bio_dst, static_cast<std::size_t>(space)),
                            asio::as_tuple(cobalt::use_op));
                        if (n > 0U)
                            ::BIO_nwrite(ext_bio_, &bio_dst, static_cast<int>(n));
                        if (rec)
                            throw boost::system::system_error(rec == asio::error::eof ? mapReadEof()
                                                                                      : rec);
                        continue;
                    }
                    throw boost::system::system_error(mapSslError(ssl_err, sys_err));
                }
            }

            template <class Parser>
            auto readHeader(boost::beast::flat_buffer& input, Parser& parser)
                -> boost::cobalt::task<void>
            {
                namespace asio = boost::asio;
                namespace beast = boost::beast;
                namespace http = boost::beast::http;
                while (!parser.is_header_done())
                {
                    if (input.size() > 0)
                    {
                        beast::error_code pec;
                        const auto used = parser.put(input.data(), pec);
                        input.consume(used);
                        if (pec && pec != http::error::need_more)
                            throw boost::system::system_error(pec);
                        if (parser.is_header_done())
                            co_return;
                    }
                    auto mb = input.prepare(8192);
                    auto [ec, n] = co_await readSome(mb.data(), mb.size());
                    if (n > 0)
                        input.commit(n);
                    if (ec)
                        throw boost::system::system_error(
                            ec == asio::error::eof ? http::error::end_of_stream : ec);
                }
            }
    };
} // namespace netdisk::service::http
