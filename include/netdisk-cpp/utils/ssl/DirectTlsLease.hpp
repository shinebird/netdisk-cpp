#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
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

namespace netdisk::utils::ssl
{
    // Shared non-template OpenSSL BIO-pair state used by DirectTlsLease.
    class DirectTlsState
    {
        protected:
            SSL* ssl_{nullptr};
            BIO* old_rbio_{nullptr};
            BIO* old_wbio_{nullptr};
            BIO* ext_bio_{nullptr};
            long old_mode_{0};
            bool eof_{false};
            bool restored_{false};
            boost::system::error_code pending_error_;

            DirectTlsState(SSL* ssl, BIO* old_rbio, BIO* old_wbio, BIO* ext_bio,
                           long old_mode) noexcept
                : ssl_(ssl), old_rbio_(old_rbio), old_wbio_(old_wbio), ext_bio_(ext_bio),
                  old_mode_(old_mode)
            {
            }

        public:
            DirectTlsState(DirectTlsState&& other) noexcept
                : ssl_(std::exchange(other.ssl_, nullptr)),
                  old_rbio_(std::exchange(other.old_rbio_, nullptr)),
                  old_wbio_(std::exchange(other.old_wbio_, nullptr)),
                  ext_bio_(std::exchange(other.ext_bio_, nullptr)), old_mode_(other.old_mode_),
                  eof_(other.eof_), restored_(std::exchange(other.restored_, true)),
                  pending_error_(other.pending_error_)
            {
            }

            DirectTlsState(const DirectTlsState&) = delete;
            auto operator=(const DirectTlsState&) -> DirectTlsState& = delete;
            auto operator=(DirectTlsState&&) -> DirectTlsState& = delete;

            ~DirectTlsState() { (void)restore(); }

        protected:
            static auto mapSslError(int ssl_err, int sys_err) noexcept -> boost::system::error_code;

            auto mapReadEof() noexcept -> boost::system::error_code;

            auto drainBuffered(char* dst, std::size_t cap, std::size_t& total,
                               boost::system::error_code& out_ec, bool& need_flush) noexcept
                -> void;

            static auto acquire(SSL* ssl, std::size_t input_size, std::size_t output_size)
                -> std::optional<DirectTlsState>;

        public:
            auto isClean() const noexcept -> bool;

            auto restore() noexcept -> bool;
    };

    // Temporarily borrows an already-handshaked TLS stream's SSL* and socket reference
    // with a caller-sized BIO pair, keeping stop_token callbacks and ConnectionPool compatibility
    // intact. Always restore() before returning the stream to a pool.
    template <class Socket> class DirectTlsLease : public DirectTlsState
    {
            using ReadResult = std::pair<boost::system::error_code, std::size_t>;

            Socket& socket_;

            DirectTlsLease(Socket& socket, DirectTlsState state) noexcept
                : DirectTlsState(std::move(state)), socket_(socket)
            {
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
                : DirectTlsState(std::move(other)), socket_(other.socket_)
            {
            }

            DirectTlsLease(const DirectTlsLease&) = delete;
            auto operator=(const DirectTlsLease&) -> DirectTlsLease& = delete;
            auto operator=(DirectTlsLease&&) -> DirectTlsLease& = delete;
            ~DirectTlsLease() = default;

            template <class Stream>
            static auto tryAcquire(Stream& stream, std::size_t input_size = 256UZ * 1024,
                                   std::size_t output_size = 17UZ * 1024)
                -> std::optional<DirectTlsLease>
            {
                auto state = acquire(stream.native_handle(), input_size, output_size);
                if (!state)
                    return std::nullopt;
                return DirectTlsLease(stream.next_layer(), std::move(*state));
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
                namespace cobalt = boost::cobalt;
                auto* dst = static_cast<char*>(dst_ptr);
                if (cap == 0U)
                    co_return ReadResult{boost::system::error_code{}, 0UZ};
                if (pending_error_)
                    co_return ReadResult{std::exchange(pending_error_, {}), 0UZ};
                if (eof_)
                    co_return ReadResult{boost::system::error_code(asio::error::eof), 0UZ};
                std::size_t total = 0;
                boost::system::error_code ec;
                bool need_flush = false;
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
                    drainBuffered(dst, cap, total, ec, need_flush);
                    if (need_flush)
                        continue;
                    if (total > 0U || ec)
                        co_return ReadResult{ec, total};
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
} // namespace netdisk::utils::ssl
