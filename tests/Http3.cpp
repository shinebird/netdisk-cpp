#include "../lib/core/http3/StreamBuffer.hpp"
#include "../lib/core/http3/UdpTransport.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http3/ByteRingBuffer.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/cobalt/run.hpp>
#include <boost/cobalt/task.hpp>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace h3 = netdisk::core::http3;
    namespace d = netdisk::core::http3::detail;

    void require(bool cond, const char* msg)
    {
        if (!cond)
            throw std::runtime_error(msg);
    }

    struct CertPair
    {
            std::string cert_pem_;
            std::string key_pem_;
    };

    auto generateSelfSignedCert(const char* san_ext) -> CertPair
    {
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(::EVP_EC_gen("P-256"),
                                                                 ::EVP_PKEY_free);
        require(pkey != nullptr, "EVP_EC_gen failed");
        std::unique_ptr<X509, decltype(&X509_free)> cert(::X509_new(), ::X509_free);
        require(cert != nullptr, "X509_new failed");
        require(::X509_set_version(cert.get(), 2) == 1, "X509_set_version failed");
        require(::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), 1) == 1, "serial failed");
        require(::X509_gmtime_adj(::X509_get_notBefore(cert.get()), -60) != nullptr, "notBefore");
        require(::X509_gmtime_adj(::X509_get_notAfter(cert.get()), 3600) != nullptr, "notAfter");
        require(::X509_set_pubkey(cert.get(), pkey.get()) == 1, "set_pubkey failed");
        std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(::X509_NAME_new(),
                                                                   ::X509_NAME_free);
        require(name != nullptr, "X509_NAME_new failed");
        require(::X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                                             reinterpret_cast<const unsigned char*>("127.0.0.1"),
                                             -1, -1, 0) == 1,
                "set CN failed");
        require(::X509_set_subject_name(cert.get(), name.get()) == 1, "set subject failed");
        require(::X509_set_issuer_name(cert.get(), name.get()) == 1, "set issuer failed");
        X509V3_CTX ctx{};
        X509V3_set_ctx_nodb(&ctx);
        ::X509V3_set_ctx(&ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> san(
            ::X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, san_ext),
            ::X509_EXTENSION_free);
        require(san != nullptr && ::X509_add_ext(cert.get(), san.get(), -1) == 1, "SAN failed");
        require(::X509_sign(cert.get(), pkey.get(), ::EVP_sha256()) > 0, "X509_sign failed");

        auto bioToString = [](auto write_fn) -> std::string
        {
            std::unique_ptr<BIO, decltype(&BIO_free)> bio(::BIO_new(::BIO_s_mem()), ::BIO_free);
            require(bio != nullptr && write_fn(bio.get()) == 1, "PEM export failed");
            char* data = nullptr;
            const long len = ::BIO_get_mem_data(bio.get(), &data);
            return std::string(data, static_cast<std::size_t>(len));
        };
        CertPair out;
        out.cert_pem_ = bioToString([&](BIO* b) { return ::PEM_write_bio_X509(b, cert.get()); });
        out.key_pem_ = bioToString(
            [&](BIO* b)
            {
                return ::PEM_write_bio_PrivateKey(b, pkey.get(), nullptr, nullptr, 0, nullptr,
                                                  nullptr);
            });
        return out;
    }

    auto makeTrustStore(const std::string& pem, const std::filesystem::path& path)
        -> netdisk::utils::ssl::TrustStore
    {
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(pem.data(), static_cast<std::streamsize>(pem.size()));
            require(out.good(), "Failed to write temp CA PEM");
        }
        return netdisk::utils::ssl::TrustStore(path.string());
    }

    void testStringUtils()
    {
        namespace su = netdisk::utils::string;
        require(su::toLowerAscii("AbC-123_XyZ") == "abc-123_xyz", "toLowerAscii failed");
        require(su::toUpperAscii("AbC-123_XyZ") == "ABC-123_XYZ", "toUpperAscii failed");
        std::string inplace = "Content-Length\x80\xFF";
        su::toLowerAsciiInPlace(inplace);
        require(inplace == "content-length\x80\xFF", "toLowerAsciiInPlace high-bit failed");
        require(su::trimAsciiOws("").empty(), "trim empty failed");
        require(su::trimAsciiOws(" \t  \t ").empty(), "trim all-ows short failed");
        require(su::trimAsciiOws(std::string(40, ' ') + "\t\t").empty(),
                "trim all-ows long failed");
        require(su::trimAsciiOws(" \t abc \t ") == "abc", "trim short failed");
        const std::string long_mid(64, 'x');
        require(su::trimAsciiOws(std::string(20, ' ') + "\t" + long_mid + "\t" +
                                 std::string(20, ' ')) == long_mid,
                "trim long padded failed");
        require(su::trimAsciiOws(" " + long_mid + "\t") == long_mid, "trim long edge failed");
        require(su::trimAsciiOws("\r\nx\r\n") == "\r\nx\r\n", "trim must preserve CRLF");
        require(su::iequalsAscii("clear", "CLEAR"), "iequals short match failed");
        require(!su::iequalsAscii("clear", "cleaX"), "iequals short mismatch failed");
        require(su::iequalsAscii("Content-Length", "content-length"), "iequals 14B match failed");
        require(!su::iequalsAscii("Content-Length", "content-lengtX"),
                "iequals 14B mismatch failed");
        const std::string big_a = std::string(100, 'a') + "Z\xFE" + std::string(100, 'b');
        const std::string big_b = std::string(100, 'A') + "z\xFE" + std::string(100, 'B');
        require(su::iequalsAscii(big_a, big_b), "iequals long match failed");
        require(!su::iequalsAscii(big_a, std::string(big_b).replace(150, 1, "x")),
                "iequals long mismatch failed");
        require(!su::iequalsAscii("\xC0", "\xE0"), "iequals must not fold non-ASCII bytes");
        require(su::parseUint64("0") == 0ULL, "parseUint64 0 failed");
        require(su::parseUint64("18446744073709551615") == UINT64_MAX, "parseUint64 max failed");
        require(!su::parseUint64("18446744073709551616").has_value(),
                "parseUint64 overflow must fail");
        require(!su::parseUint64("").has_value() && !su::parseUint64("12a").has_value() &&
                    !su::parseUint64("-1").has_value(),
                "parseUint64 invalid must fail");
    }

    void testAltSvcParser()
    {
        const auto h1 = h3::parseAltSvcH3(R"(h3=":8443"; ma=3600)", 443);
        require(h1 && !h1->clear_ && h1->port_ == 8443 && h1->max_age_sec_ == 3600,
                "Basic Alt-Svc parse failed");
        const auto h2 = h3::parseAltSvcH3(R"(h2=":443", H3=":9443"; ma=999999)", 443);
        require(h2 && !h2->clear_ && h2->port_ == 9443 && h2->max_age_sec_ == 86400,
                "Multi-entry / max-age clamp Alt-Svc parse failed");
        const auto h3_clear = h3::parseAltSvcH3("clear", 8443);
        require(h3_clear && h3_clear->clear_ && h3_clear->port_ == 8443,
                "Alt-Svc clear parse failed");
        const auto h3_zero = h3::parseAltSvcH3(R"(h3=":8443"; ma=0)", 8443);
        require(h3_zero && h3_zero->clear_, "Alt-Svc ma=0 clear failed");
        require(!h3::parseAltSvcH3(R"(h3="evil.example:8443"; ma=60)", 8443).has_value(),
                "Cross-origin Alt-Svc must be rejected");
        require(!h3::parseAltSvcH3(R"(h3=":99999")", 8443).has_value(),
                "Out-of-range Alt-Svc port must be rejected");
    }

    void testByteRingBuffer()
    {
        h3::ByteRingBuffer ring;
        std::string src(100000, '\0');
        for (std::size_t i = 0; i < src.size(); ++i)
            src[i] = static_cast<char>('a' + (i % 26));
        ring.append(reinterpret_cast<const std::byte*>(src.data()), 40000);
        std::string dst(100000, '\0');
        const std::size_t d1 =
            ring.drain(std::span(reinterpret_cast<std::byte*>(dst.data()), 25000));
        require(d1 == 25000 && ring.size() == 15000, "ByteRingBuffer partial drain failed");
        ring.append(reinterpret_cast<const std::byte*>(src.data() + 40000), 60000);
        require(ring.size() == 75000, "ByteRingBuffer wrap/grow failed");
        const std::size_t d2 =
            ring.drain(std::span(reinterpret_cast<std::byte*>(dst.data() + d1), 75000));
        require(d2 == 75000 && ring.size() == 0 && dst == src, "ByteRingBuffer integrity failed");
    }

    void testStreamSendRing()
    {
        d::StreamSendRing ring(16);
        auto w1 = ring.writeSpan();
        require(w1.size() == 16, "Expected full initial writeSpan");
        std::memcpy(w1.data(), "0123456789ab", 12);
        ring.commitWrite(12, false);
        require(ring.bufferedBytes() == 12 && ring.unsentBytes() == 12 && ring.writableBytes() == 4,
                "Unexpected ring counters after write 1");

        std::array<nghttp3_vec, 2> vecs{};
        auto [cnt1, eof1] = ring.takeReadable(vecs);
        require(cnt1 == 1 && !eof1 && vecs[0].len == 12, "takeReadable 1 failed");
        require(ring.bufferedBytes() == 12 && ring.unsentBytes() == 0,
                "takeReadable must not free unacked bytes");
        auto [cnt_dup, eof_dup] = ring.takeReadable(vecs);
        require(cnt_dup == 0 && !eof_dup, "Repeated takeReadable must not re-emit bytes");

        std::vector<h3::DataCompletion> wakes;
        ring.acknowledge(10, wakes);
        require(ring.bufferedBytes() == 2 && ring.writableBytes() == 14,
                "acknowledge 10 bytes failed");

        // Wrap around the 16-byte buffer.
        auto w2 = ring.writeSpan();
        require(w2.size() == 4, "Expected contiguous tail of 4 bytes");
        std::memcpy(w2.data(), "cdef", 4);
        ring.commitWrite(4, false);
        auto w3 = ring.writeSpan();
        require(w3.size() == 10, "Expected wrapped head of 10 bytes");
        std::memcpy(w3.data(), "ABCDEFGHIJ", 10);
        ring.commitWrite(10, true);

        auto [cnt2, eof2] = ring.takeReadable(vecs);
        require(cnt2 == 2 && eof2, "Expected 2 wrapped slices with EOF");
        std::string combined(reinterpret_cast<const char*>(vecs[0].base), vecs[0].len);
        combined.append(reinterpret_cast<const char*>(vecs[1].base), vecs[1].len);
        require(combined == "cdefABCDEFGHIJ", "Wrapped slice payload mismatch");

        ring.acknowledge(20, wakes);
        require(ring.bufferedBytes() == 0, "acknowledge clamp past read_pos_ failed");
        ring.markClosed(wakes);
        require(ring.closed(), "markClosed failed");
    }

    void testUsoState()
    {
        d::UsoState uso;
        require(uso.canUse(true, 32, 32, 45, 46464, 131072), "Initial USO should be usable");
        require(!uso.canUse(true, 32, 32, 45, 46464, 32768), "USO must wait for initial ACKs");
        uso.observe(1, 512 * 1024, true);
        require(uso.backoff_ && !uso.latched_, "First loss should back off without latching");
        require(!uso.canUse(true, 32, 32, 45, 46464, 131072), "USO must pause during backoff");
        uso.observe(1, 2 * 1024 * 1024, true);
        require(!uso.backoff_ && !uso.latched_, "Large cwnd without new loss should recover");
        uso.observe(2, 512 * 1024, true);
        require(uso.latched_, "Second loss trip must latch fallback");
        uso.observe(2, 4 * 1024 * 1024, true);
        require(!uso.canUse(true, 32, 32, 45, 46464, 131072), "Latched USO must stay off");
    }

    auto readAll(const std::shared_ptr<h3::ClientStreamHandle>& stream) -> cobalt::task<std::string>
    {
        std::string out;
        std::array<std::byte, 4096> buf{};
        for (;;)
        {
            const std::size_t n = co_await stream->asyncReadData(buf);
            if (n == 0UZ)
                break;
            out.append(reinterpret_cast<const char*>(buf.data()), n);
        }
        co_return out;
    }

    auto testLoopbackRoundTrip() -> cobalt::task<void>
    {
        const auto good = generateSelfSignedCert("IP:127.0.0.1");
        const auto bad = generateSelfSignedCert("IP:127.0.0.1");
        const auto tmp = std::filesystem::temp_directory_path();
        const auto good_ca_path = tmp / "netdisk_h3_test_good_ca.pem";
        const auto bad_ca_path = tmp / "netdisk_h3_test_bad_ca.pem";
        struct Cleanup
        {
                std::filesystem::path a_, b_;
                ~Cleanup()
                {
                    std::error_code ec;
                    std::filesystem::remove(a_, ec);
                    std::filesystem::remove(b_, ec);
                }
        } cleanup{good_ca_path, bad_ca_path};

        const auto good_trust = makeTrustStore(good.cert_pem_, good_ca_path);
        const auto bad_trust = makeTrustStore(bad.cert_pem_, bad_ca_path);

        asio::io_context io;
        netdisk::core::work::WorkManager workers(io.get_executor(), {});
        netdisk::core::http::Config config(8443, 1, nullptr, nullptr, nullptr, workers);

        h3::Server server(io.get_executor(), config,
                          {.max_udp_payload_ = 1452UZ, .uso_mode_ = "auto", .uso_latch_ = true});
        server.setAuthorizationHandler(
            [](const h3::Request& req, netdisk::core::http::Config&, std::int64_t& owner)
            {
                owner = 42;
                return req.header("x-test-auth") == "ok";
            });
        server.addHandler("GET", "/hello",
                          [](h3::ResponseStream& resp, const h3::Request&,
                             const boost::urls::matches&, netdisk::core::http::Config&,
                             std::uint64_t) -> cobalt::task<void>
                          {
                              resp.sendStaticBody(200U, "text/plain", "hello-http3");
                              co_return;
                          });
        server.addHandler("POST", "/echo",
                          [](h3::ResponseStream& resp, const h3::Request& req,
                             const boost::urls::matches&, netdisk::core::http::Config&,
                             std::uint64_t) -> cobalt::task<void>
                          {
                              resp.sendStaticBody(200U, "application/json", req.body_);
                              co_return;
                          },
                          1024UZ);
        server.initSSL(good.cert_pem_, good.key_pem_);
        server.prepare({asio::ip::make_address("127.0.0.1"), 0});
        const std::uint16_t port = server.port();
        require(port != 0, "Server failed to bind ephemeral UDP port");
        server.start([](std::exception_ptr) {});

        std::jthread server_thread([&] { io.run(); });
        const asio::ip::udp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
        const auto ex = co_await cobalt::this_coro::executor;

        // 1. Wrong CA must fail handshake.
        bool bad_ca_failed = false;
        try
        {
            h3::ClientTlsOptions bad_opts{.verify_peer_ = true, .trust_ = bad_trust};
            auto s = co_await h3::ClientSession::connect(ex, ep, "127.0.0.1", bad_opts,
                                                         std::chrono::seconds(3));
            s->close();
        }
        catch (const std::exception&)
        {
            bad_ca_failed = true;
        }
        require(bad_ca_failed, "HTTP/3 client accepted untrusted CA certificate");

        // 2. GET + unauthorized + POST echo on trusted session.
        h3::ClientTlsOptions good_opts{.verify_peer_ = true, .trust_ = good_trust};
        auto s1 = co_await h3::ClientSession::connect(ex, ep, "127.0.0.1", good_opts,
                                                      std::chrono::seconds(5));
        const std::vector<std::pair<std::string, std::string>> auth_hdr{
            {"x-test-auth", "ok"}
        };
        auto get_stream = s1->openStream("GET", "127.0.0.1", "/hello", auth_hdr);
        const auto get_hdrs = co_await get_stream->asyncReadHeaders();
        require(get_hdrs.status_code_ == 200U, "GET /hello status mismatch");
        require(co_await readAll(get_stream) == "hello-http3", "GET /hello body mismatch");

        const std::vector<std::pair<std::string, std::string>> no_auth{};
        auto unauth = s1->openStream("GET", "127.0.0.1", "/hello", no_auth);
        const auto unauth_hdrs = co_await unauth->asyncReadHeaders();
        require(unauth_hdrs.status_code_ == 401U, "Unauthorized request must return 401");

        const std::string payload = R"({"msg":"http3-post"})";
        auto post_stream = s1->openStream("POST", "127.0.0.1", "/echo", auth_hdr, payload);
        const auto post_hdrs = co_await post_stream->asyncReadHeaders();
        require(post_hdrs.status_code_ == 200U, "POST /echo status mismatch");
        require(co_await readAll(post_stream) == payload, "POST /echo body mismatch");

        // Give server a moment to deliver TLS 1.3 NewSessionTicket if needed.
        s1->close();

        // 3. Second connection should succeed (and reuse ticket when delivered).
        auto s2 = co_await h3::ClientSession::connect(ex, ep, "127.0.0.1", good_opts,
                                                      std::chrono::seconds(5));
        auto get2 = s2->openStream("GET", "127.0.0.1", "/hello", auth_hdr);
        require((co_await get2->asyncReadHeaders()).status_code_ == 200U,
                "Second connection GET failed");
        require(co_await readAll(get2) == "hello-http3", "Second connection body mismatch");
        std::cout << "session_reused=" << (s2->sessionReused() ? "true" : "false") << '\n';
        s2->close();

        server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(2));
        workers.requestStop();
        server_thread.join();
        workers.join();
    }
} // namespace

auto main() -> int
{
    try
    {
        testStringUtils();
        testAltSvcParser();
        testByteRingBuffer();
        testStreamSendRing();
        testUsoState();
        cobalt::run(testLoopbackRoundTrip());
        std::cout << "All HTTP/3 unit tests passed\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "HTTP/3 test failed: " << e.what() << '\n';
        return 1;
    }
}
