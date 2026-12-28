#include "netdisk-cpp/utils/ssl/DirectTlsLease.hpp"

#include <boost/asio/ssl/error.hpp>

namespace netdisk::utils::ssl
{
    auto DirectTlsState::mapSslError(int ssl_err, int sys_err) noexcept -> boost::system::error_code
    {
        namespace asio = boost::asio;
        if (ssl_err == SSL_ERROR_SSL)
            return {sys_err, asio::error::get_ssl_category()};
        if (ssl_err == SSL_ERROR_SYSCALL)
            return sys_err == 0
                       ? boost::system::error_code(asio::ssl::error::unspecified_system_error)
                       : boost::system::error_code(sys_err, asio::error::get_ssl_category());
        return asio::ssl::error::unexpected_result;
    }

    auto DirectTlsState::mapReadEof() noexcept -> boost::system::error_code
    {
        namespace asio = boost::asio;
        if (::BIO_ctrl_pending(ext_bio_) > 0U || ::BIO_ctrl_wpending(ext_bio_) > 0U ||
            (::SSL_get_shutdown(ssl_) & SSL_RECEIVED_SHUTDOWN) == 0)
            return asio::ssl::error::stream_truncated;
        eof_ = true;
        return asio::error::eof;
    }

    auto DirectTlsState::drainBuffered(char* dst, std::size_t cap, std::size_t& total,
                                       boost::system::error_code& out_ec, bool& need_flush) noexcept
        -> void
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

    auto DirectTlsState::acquire(SSL* ssl, std::size_t input_size, std::size_t output_size)
        -> std::optional<DirectTlsState>
    {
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
        ::SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        return DirectTlsState(ssl, old_rbio, old_wbio, ext_bio, old_mode);
    }

    auto DirectTlsState::isClean() const noexcept -> bool
    {
        return !restored_ && !eof_ && !pending_error_ && ::SSL_pending(ssl_) == 0 &&
               ::BIO_ctrl_pending(ext_bio_) == 0 && ::BIO_ctrl_wpending(ext_bio_) == 0;
    }

    auto DirectTlsState::restore() noexcept -> bool
    {
        if (restored_)
            return false;
        restored_ = true;
        const bool clean = !eof_ && !pending_error_ && ::SSL_pending(ssl_) == 0 &&
                           ::BIO_ctrl_pending(ext_bio_) == 0 && ::BIO_ctrl_wpending(ext_bio_) == 0;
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
} // namespace netdisk::utils::ssl
