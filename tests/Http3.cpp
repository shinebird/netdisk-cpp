#include "../lib/core/http3/StreamBuffer.hpp"
#include "../lib/core/http3/UdpTransport.hpp"
#include "Http3Lifecycle.hpp"
#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationRules.hpp"
#include "netdisk-cpp/controller/http3/Controller.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http3/ByteRingBuffer.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/repository/generic/UserRepository.hpp"
#include "netdisk-cpp/repository/sqlite/DownloadRepository.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/ssl/TrustStore.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <array>
#include <atomic>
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
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/cobalt/join.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/run.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

#include <SQLiteCpp/SQLiteCpp.h>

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

    auto makeSingleFileTar(std::string_view entry_name, std::string_view payload) -> std::string
    {
        std::string out(512UZ, '\0');
        std::memcpy(out.data(), entry_name.data(), std::min<std::size_t>(entry_name.size(), 99UZ));
        std::memcpy(out.data() + 100, "0000644\0", 8);
        std::memcpy(out.data() + 108, "0000000\0", 8);
        std::memcpy(out.data() + 116, "0000000\0", 8);
        char size_oct[12]{};
        std::snprintf(size_oct, sizeof(size_oct), "%011llo",
                      static_cast<unsigned long long>(payload.size()));
        std::memcpy(out.data() + 124, size_oct, 12);
        std::memcpy(out.data() + 136, "00000000000\0", 12);
        std::memset(out.data() + 148, ' ', 8);
        out[156] = '0';
        std::memcpy(out.data() + 257, "ustar\0", 6);
        std::memcpy(out.data() + 263, "00", 2);
        unsigned sum = 0U;
        for (std::size_t i = 0; i < 512UZ; ++i)
            sum += static_cast<unsigned char>(out[i]);
        char cksum[8]{};
        std::snprintf(cksum, sizeof(cksum), "%06o", sum);
        std::memcpy(out.data() + 148, cksum, 6);
        out[154] = '\0';
        out[155] = ' ';
        out.append(payload);
        const std::size_t pad = (512UZ - (payload.size() % 512UZ)) % 512UZ;
        out.append(pad, '\0');
        out.append(1024UZ, '\0');
        return out;
    }

    auto sha256Raw(std::string_view data) -> std::string
    {
        netdisk::utils::Sha256 h;
        h.add(data);
        return h.digest();
    }

    struct TestUserStore
    {
            netdisk::repository::User user_;

            auto invalidUser() const -> netdisk::repository::User
            {
                auto out = user_;
                out.setId(netdisk::data::User::invalid_id_);
                out.setUsername({});
                out.setPassword({});
                return out;
            }

            auto findById(std::int64_t id) -> netdisk::repository::User
            {
                return id == user_.getId() ? user_ : invalidUser();
            }

            auto findByName(std::string_view name) -> netdisk::repository::User
            {
                return name == user_.getUsername() ? user_ : invalidUser();
            }

            [[nodiscard]] auto identity() const -> std::string { return "test-memory-users"; }
    };

    void testLegacyDownloadSchemaMigration()
    {
        const auto dir = std::filesystem::temp_directory_path() / "netdisk_h3_legacy_db_test";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir);
        struct Cleanup
        {
                std::filesystem::path p_;
                ~Cleanup()
                {
                    std::error_code e;
                    std::filesystem::remove_all(p_, e);
                }
        } cleanup{dir};

        // Seed legacy schema without 'http3' / 'http3-auto'.
        {
            SQLite::Database db((dir / "downloads.db").string(),
                                SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
            db.exec(
                "CREATE TABLE download_task("
                "task_id TEXT PRIMARY KEY, server TEXT NOT NULL, username TEXT NOT NULL,"
                "protocol TEXT NOT NULL CHECK(protocol IN ('http','grpc')),"
                "remote_path TEXT NOT NULL, local_path TEXT NOT NULL,"
                "stage_identity TEXT NOT NULL, file_version TEXT NOT NULL,"
                "prefix_sha256 BLOB NOT NULL, expected_sha256 BLOB NOT NULL,"
                "final_sha256 BLOB NOT NULL,"
                "state TEXT NOT NULL CHECK(state IN "
                "('DOWNLOADING','PAUSED','STALE','FAILED','READY','PUBLISHING')),"
                "file_size INTEGER NOT NULL CHECK(file_size>=0),"
                "confirmed_bytes INTEGER NOT NULL CHECK(confirmed_bytes BETWEEN 0 AND file_size),"
                "grpc_port INTEGER NOT NULL CHECK(grpc_port BETWEEN 0 AND 65535),"
                "overwrite INTEGER NOT NULL CHECK(overwrite IN (0,1)),"
                "updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')))");
            SQLite::Statement ins(
                db, "INSERT INTO download_task("
                    "task_id,server,username,protocol,remote_path,local_path,stage_identity,"
                    "file_version,prefix_sha256,expected_sha256,final_sha256,state,file_size,"
                    "confirmed_bytes,grpc_port,overwrite) VALUES("
                    "'legacy1','https://127.0.0.1:8443','u','http','/r','/l','sid','v1',"
                    "?,X'',X'','PAUSED',10,0,0,0)");
            const std::string pfx(32, '\x11');
            ins.bind(1, pfx.data(), 32);
            ins.exec();
        }

        netdisk::repository::sqlite::DownloadRepository repo(dir,
                                                             netdisk::repository::OpenMode::create);
        const auto legacy = repo.load("legacy1");
        require(legacy.protocol_ == "http" && legacy.size_ == 10, "Legacy row lost on migration");

        auto rec_h3 = legacy;
        rec_h3.task_ = "h3_task";
        rec_h3.protocol_ = "http3";
        repo.insert(rec_h3);
        auto rec_auto = legacy;
        rec_auto.task_ = "h3_auto_task";
        rec_auto.protocol_ = "http3-auto";
        repo.insert(rec_auto);
        require(repo.load("h3_task").protocol_ == "http3", "http3 insert after migration failed");
        require(repo.load("h3_auto_task").protocol_ == "http3-auto",
                "http3-auto insert after migration failed");
        std::cout << "PASS legacy download_task SQLite migration\n";
    }

    auto testPhase2Primitives() -> cobalt::task<void>
    {
        const auto good = generateSelfSignedCert("IP:127.0.0.1");
        const auto tmp = std::filesystem::temp_directory_path();
        const auto ca_path = tmp / "netdisk_h3_p2_ca.pem";
        struct Cleanup
        {
                std::filesystem::path a_;
                ~Cleanup()
                {
                    std::error_code e;
                    std::filesystem::remove(a_, e);
                }
        } cleanup{ca_path};
        const auto trust = makeTrustStore(good.cert_pem_, ca_path);

        asio::io_context io;
        netdisk::core::work::WorkManager workers(io.get_executor(), {});
        netdisk::core::http::Config config(8443, 1, nullptr, nullptr, nullptr, workers);

        std::string server_trailer_digest;
        std::size_t server_stream_bytes = 0UZ;
        std::atomic_bool drain_handler_finished{false};

        h3::Server server(io.get_executor(), config,
                          {.max_udp_payload_ = 1452UZ, .uso_mode_ = "auto", .uso_latch_ = true});
        server.setAuthorizationHandler(
            [](const h3::Request& req, netdisk::core::http::Config&, std::int64_t& owner)
            {
                owner = 7;
                return req.header("x-test-auth") == "ok";
            });
        // Streaming 18 MiB upload (> 4 MiB backpressure & > 16 MiB flow control window) + trailer
        // + 100-continue.
        server.addHandler(
            "POST", "/stream-upload",
            [&](h3::ResponseStream& resp, const h3::Request& req, const boost::urls::matches&,
                netdisk::core::http::Config&, std::uint64_t) -> cobalt::task<void>
            {
                if (req.header("x-reject") == "1")
                {
                    resp.errorReply(403U, "rejected-early");
                    co_return;
                }
                if (req.header("expect") == "100-continue")
                    require(resp.sendInterim(100U), "sendInterim(100) failed");
                std::array<char, 64UZ * 1024UZ> buf{};
                std::size_t total = 0UZ;
                while (const std::size_t n = co_await resp.readBody(buf))
                    total += n;
                server_stream_bytes = total;
                server_trailer_digest =
                    std::string(resp.bodyTrailers().empty() ? std::string_view{}
                                                            : resp.bodyTrailers().front().second);
                resp.sendStaticBody(200U, "text/plain",
                                    std::to_string(total) + "|" + server_trailer_digest);
            },
            h3::RouteOptions{.body_limit_ = 0UZ, .streaming_request_ = true});
        // Full-duplex echo: sends ACK line for each 64 KiB chunk while still reading body.
        server.addHandler("POST", "/duplex",
                          [](h3::ResponseStream& resp, const h3::Request&,
                             const boost::urls::matches&, netdisk::core::http::Config&,
                             std::uint64_t) -> cobalt::task<void>
                          {
                              require(resp.openStreamResponse(200U, "application/x-ndjson"),
                                      "openStreamResponse failed");
                              std::array<char, 64UZ * 1024UZ> buf{};
                              std::size_t total = 0UZ;
                              while (const std::size_t n = co_await resp.readBody(buf))
                              {
                                  total += n;
                                  const std::string line = std::to_string(total) + "\n";
                                  co_await resp.writeStreamData(line, false);
                              }
                              co_await resp.writeStreamData({}, true);
                              resp.finishStreamResponse();
                          },
                          h3::RouteOptions{.body_limit_ = 0UZ, .streaming_request_ = true});
        // Slow handler to verify graceful drain waits instead of dropping immediately.
        server.addHandler("GET", "/slow",
                          [&](h3::ResponseStream& resp, const h3::Request&,
                              const boost::urls::matches&, netdisk::core::http::Config&,
                              std::uint64_t) -> cobalt::task<void>
                          {
                              asio::steady_timer t(co_await cobalt::this_coro::executor);
                              t.expires_after(std::chrono::milliseconds(150));
                              co_await t.async_wait(cobalt::use_op);
                              drain_handler_finished.store(true);
                              resp.sendStaticBody(200U, "text/plain", "drained-ok");
                          });

        server.initSSL(good.cert_pem_, good.key_pem_);
        server.prepare({asio::ip::make_address("127.0.0.1"), 0});
        const std::uint16_t port = server.port();
        server.start([](std::exception_ptr) {});
        std::jthread server_thread([&] { io.run(); });
        std::shared_ptr<h3::ClientSession> session;
        const boost::scope::scope_exit stop_p2(
            [&]
            {
                if (session)
                    session->close();
                server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(2));
                workers.requestStop();
                if (server_thread.joinable())
                    server_thread.join();
                workers.join();
            });

        const asio::ip::udp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
        const auto ex = co_await cobalt::this_coro::executor;
        h3::ClientTlsOptions tls_opts{.verify_peer_ = true, .trust_ = trust};
        session = co_await h3::ClientSession::connect(ex, ep, "127.0.0.1", tls_opts,
                                                      std::chrono::seconds(5));

        // 1. Early 403 rejection before sending body.
        {
            const std::vector<std::pair<std::string, std::string>> hdrs{
                {"x-test-auth",           "ok"},
                {   "x-reject",            "1"},
                {     "expect", "100-continue"},
            };
            auto st = session->openStreamingStream("POST", "127.0.0.1", "/stream-upload", hdrs);
            const unsigned interim = co_await st->asyncReadInterim();
            require(interim == 403U, "Expected early 403 from asyncReadInterim");
            const auto resp = co_await st->asyncReadHeaders();
            require(resp.status_code_ == 403U && co_await readAll(st) == "rejected-early",
                    "Early 403 response mismatch");
        }

        // 2. 18 MiB streaming upload + 100-continue + Content-Digest trailer.
        {
            const std::size_t total_len = 18UZ * 1024UZ * 1024UZ + 123UZ;
            std::string payload(total_len, 'Z');
            const std::string expected_digest =
                netdisk::service::http::contentDigest(sha256Raw(payload));
            const std::vector<std::pair<std::string, std::string>> hdrs{
                {"x-test-auth",             "ok"},
                {     "expect",   "100-continue"},
                {    "trailer", "content-digest"},
            };
            auto st =
                session->openStreamingStream("POST", "127.0.0.1", "/stream-upload", hdrs, true);
            require((co_await st->asyncReadInterim()) == 100U, "Expected 100 Continue");
            for (std::size_t off = 0UZ; off < total_len; off += 256UZ * 1024UZ)
            {
                const std::size_t n = std::min(256UZ * 1024UZ, total_len - off);
                co_await st->asyncWriteData(
                    std::span(reinterpret_cast<const std::byte*>(payload.data() + off), n), false);
            }
            co_await st->asyncWriteData({}, true);
            const std::vector<std::pair<std::string, std::string>> tr{
                {"content-digest", expected_digest},
            };
            st->submitTrailers(tr);
            const auto resp = co_await st->asyncReadHeaders();
            require(resp.status_code_ == 200U, "Streaming upload status mismatch");
            const auto body = co_await readAll(st);
            require(body == std::to_string(total_len) + "|" + expected_digest,
                    "Streaming upload body/trailer mismatch");
            require(server_stream_bytes == total_len && server_trailer_digest == expected_digest,
                    "Server streaming upload check failed");
        }

        // 3. Full-duplex NDJSON ACKs while uploading.
        {
            const std::vector<std::pair<std::string, std::string>> hdrs{
                {"x-test-auth", "ok"},
            };
            auto st = session->openStreamingStream("POST", "127.0.0.1", "/duplex", hdrs, false);
            const std::string chunk(64UZ * 1024UZ, 'D');
            std::string acks;
            auto writer = [&]() -> cobalt::task<void>
            {
                for (int i = 0; i < 4; ++i)
                {
                    co_await st->asyncWriteData(
                        std::span(reinterpret_cast<const std::byte*>(chunk.data()), chunk.size()),
                        i == 3);
                }
            };
            auto reader = [&]() -> cobalt::task<void>
            {
                const auto resp = co_await st->asyncReadHeaders();
                require(resp.status_code_ == 200U, "Duplex status mismatch");
                acks = co_await readAll(st);
            };
            co_await cobalt::join(writer(), reader());
            require(acks.find("262144\n") != std::string::npos, "Duplex final ACK missing");
        }

        // 4. Stats check + graceful drain waiting for in-flight handler.
        const auto cstats = session->stats();
        const auto sstats = server.stats();
        require(cstats.pkt_sent_ > 0ULL && sstats.pkt_sent_ > 0ULL,
                "ConnectionStats pkt_sent == 0");
        {
            const std::vector<std::pair<std::string, std::string>> hdrs{
                {"x-test-auth", "ok"},
            };
            auto slow = session->openStream("GET", "127.0.0.1", "/slow", hdrs);
            asio::steady_timer trigger(ex);
            trigger.expires_after(std::chrono::milliseconds(30));
            co_await trigger.async_wait(cobalt::use_op);
            server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(3));
            // Observe the peer's actual GOAWAY before the in-flight response finishes.
            for (unsigned i = 0; i < 100 && session->accepting(); ++i)
            {
                trigger.expires_after(std::chrono::milliseconds(2));
                co_await trigger.async_wait(cobalt::use_op);
            }
            require(session->isAlive() && !session->accepting(),
                    "GOAWAY not observed during drain");
            const auto resp = co_await slow->asyncReadHeaders();
            require(resp.status_code_ == 200U && co_await readAll(slow) == "drained-ok",
                    "Graceful drain failed to complete in-flight handler");
            require(drain_handler_finished.load(), "Drain finished before handler");
        }
        session->close();
        session.reset();
        std::cout << "PASS Phase 2 core/http3 streaming, backpressure, trailers, 100-continue, "
                     "duplex, stats, graceful drain\n";
    }

    auto testPhase2Routes() -> cobalt::task<void>
    {
        namespace json = boost::json;
        const auto good = generateSelfSignedCert("IP:127.0.0.1");
        const auto root = std::filesystem::temp_directory_path() / "netdisk_h3_p2_routes";
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root / "files");
        std::filesystem::create_directories(root / "extract_ok");
        std::filesystem::create_directories(root / "extract_bad");
        struct Cleanup
        {
                std::filesystem::path p_;
                ~Cleanup()
                {
                    std::error_code e;
                    std::filesystem::remove_all(p_, e);
                }
        } cleanup{root};

        const auto ca_path = root / "ca.pem";
        const auto trust = makeTrustStore(good.cert_pem_, ca_path);
        const auto sample = root / "files" / "sample.txt";
        {
            std::ofstream out(sample, std::ios::binary);
            out << "phase2-route-payload";
        }

        asio::io_context io;
        netdisk::core::work::WorkManager workers(io.get_executor(), {});
        TestUserStore raw_store;
        raw_store.user_.setId(1);
        raw_store.user_.setUsername("alice");
        raw_store.user_.setPassword("secret123");
        raw_store.user_.setAuth(netdisk::data::User::Auth::administrator);
        auto user_store = netdisk::repository::UserStore(&raw_store);
        netdisk::controller::security::UserAuthenticator auth;
        netdisk::controller::http::security::AuthorizationManager auth_mgr;
        using enum boost::beast::http::verb;
        auth_mgr.addAuthorizationHandler(
            head, "/service/file/batchDownload/item/{name}",
            netdisk::controller::http::security::authorization_rules::serviceGet);
        auth_mgr.addAuthorizationHandler(
            get, "/service/{path+}",
            netdisk::controller::http::security::authorization_rules::serviceGet);
        auth_mgr.addAuthorizationHandler(
            post, "/service/{path+}",
            netdisk::controller::http::security::authorization_rules::servicePost);

        netdisk::core::http::Config config(8443, 1, &user_store, &auth, &auth_mgr, workers);
        config.searches_ = std::make_shared<netdisk::service::files::SearchBudget>();
        netdisk::service::transfer::BatchDownloadService batches(
            [&auth](std::string_view name, std::string_view digest)
            {
                if (auto tokens = auth.getTokens(std::string(name)))
                    for (const auto& t : *tokens)
                        if (sha256Raw(t) == digest)
                            return true;
                return false;
            },
            workers.drainToken());
        config.batches_ = &batches;
        netdisk::service::session::SessionService sessions(
            workers, user_store,
            [&auth](std::int64_t owner, const std::string& token,
                    const std::optional<std::string>& verified)
            { return auth.revoke(owner, token, verified); });
        config.sessions_ = &sessions;
        auto files = std::make_shared<netdisk::service::http::FileDownloads>(io.get_executor(),
                                                                             workers.drainToken());
        auto tickets = std::make_shared<netdisk::service::http::ArchiveTickets>(
            io.get_executor(), workers.drainToken());
        auto receipts =
            std::make_shared<netdisk::service::http::BatchUploadReceipts>(io.get_executor());
        netdisk::core::http::config::CORSRegistration cors;
        cors.setAllowHeaders(boost::beast::http::field::unknown);
        cors.setAllowMethods(get, post, delete_, put, options);
        cors.setAllowOrigin("*");
        cors.setMaxAge(3600);
        config.getCORS().addMapping("/{path+}", std::move(cors));

        h3::Server server(io.get_executor(), config,
                          {.max_udp_payload_ = 1452UZ, .uso_mode_ = "auto", .uso_latch_ = true});
        netdisk::controller::http3::registerAll(server, receipts,
                                                {.files_ = files, .tickets_ = tickets});
        server.initSSL(good.cert_pem_, good.key_pem_);
        server.prepare({asio::ip::make_address("127.0.0.1"), 0});
        const std::uint16_t port = server.port();
        config.http3_port_ = port;
        server.start([](std::exception_ptr) {});
        workers.start();
        std::jthread server_thread([&] { io.run(); });
        std::shared_ptr<h3::ClientSession> session;
        const boost::scope::scope_exit stop_routes(
            [&]
            {
                if (session)
                    session->close();
                server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(2));
                workers.requestStop();
                if (server_thread.joinable())
                    server_thread.join();
                workers.join();
            });

        const asio::ip::udp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
        const std::string authority = "127.0.0.1:" + std::to_string(port);
        const auto ex = co_await cobalt::this_coro::executor;
        session = co_await h3::ClientSession::connect(
            ex, ep, "127.0.0.1", {.verify_peer_ = true, .trust_ = trust}, std::chrono::seconds(5));

        auto doReq =
            [&](std::string_view method, std::string_view path, const h3::Headers& hdrs,
                std::string body = {}) -> cobalt::task<std::pair<h3::ResponseHeaders, std::string>>
        {
            auto st = session->openStream(method, authority, path, hdrs, std::move(body));
            auto rh = co_await st->asyncReadHeaders();
            auto rb = co_await readAll(st);
            co_return {std::move(rh), std::move(rb)};
        };

        // 1. OPTIONS CORS preflight
        {
            const auto [rh, rb] = co_await doReq(
                "OPTIONS", "/service/capabilities",
                {
                    {                       "origin", "https://" + authority},
                    {"access-control-request-method",                  "GET"}
            });
            require(rh.status_code_ == 204U && rh.header("access-control-allow-origin") == "*",
                    "OPTIONS CORS preflight failed");
        }
        // 2. POST /login over HTTP/3
        std::string token;
        {
            const std::string body = R"({"username":"alice","password":"secret123"})";
            const auto [rh, rb] = co_await doReq("POST", "/login",
                                                 {
                                                     {"content-type", "application/json"}
            },
                                                 body);
            require(rh.status_code_ == 200U, "POST /login failed");
            const auto doc = json::parse(rb);
            require(doc.at("loginStatus") == "success", "loginStatus != success");
            token = std::string(doc.at("Token").as_string());
        }
        const h3::Headers auth_hdr{
            {"username", "alice"},
            {   "token",   token}
        };
        const h3::Headers auth_json{
            {    "username",                "alice"},
            {       "token",                  token},
            {"content-type",     "application/json"},
            {      "origin", "https://" + authority},
        };

        // 3. GET /service/capabilities verifies http3.upload == true
        {
            const auto [rh, rb] = co_await doReq("GET", "/service/capabilities", auth_hdr);
            require(rh.status_code_ == 200U, "capabilities failed");
            const auto doc = json::parse(rb);
            require(doc.at("http3").at("upload") == true && doc.at("http3").at("download") == true,
                    "capabilities.http3 flags mismatch");
        }

        // 4. Archive upload: reject Transfer-Encoding: chunked (RFC 9114), reject bad digest,
        //    accept valid Content-Digest trailer.
        const std::string tar_bytes = makeSingleFileTar("hello.txt", "h3-archive-ok");
        const std::string tar_digest = netdisk::service::http::contentDigest(sha256Raw(tar_bytes));
        {
            h3::Headers bad_te = auth_hdr;
            bad_te.emplace_back("content-type", "application/octet-stream");
            bad_te.emplace_back("transfer-encoding", "chunked");
            bad_te.emplace_back("trailer", "content-digest");
            bad_te.emplace_back(
                "netdisk-archive-directory",
                netdisk::utils::url::encodeBase64((root / "extract_bad").string()).value());
            bad_te.emplace_back("netdisk-archive-method", "tar");
            bool rejected = false;
            try
            {
                auto te_session = co_await h3::ClientSession::connect(
                    ex, ep, "127.0.0.1", {.verify_peer_ = true, .trust_ = trust},
                    std::chrono::seconds(5));
                auto st = te_session->openStreamingStream(
                    "POST", authority, "/service/file/upload/archive", bad_te, true);
                const auto resp = co_await st->asyncReadHeaders();
                rejected = (resp.status_code_ == 400U);
                te_session->close();
            }
            catch (const std::exception&)
            {
                rejected = true;
            }
            require(
                rejected,
                "HTTP/3 archive upload must reject Transfer-Encoding: chunked (400 or H3 error)");
        }
        {
            h3::Headers hdrs = auth_hdr;
            hdrs.emplace_back("content-type", "application/octet-stream");
            hdrs.emplace_back("trailer", "content-digest");
            hdrs.emplace_back(
                "netdisk-archive-directory",
                netdisk::utils::url::encodeBase64((root / "extract_bad").string()).value());
            hdrs.emplace_back("netdisk-archive-method", "tar");
            auto st = session->openStreamingStream("POST", authority,
                                                   "/service/file/upload/archive", hdrs, true);
            co_await st->asyncWriteData(
                std::span(reinterpret_cast<const std::byte*>(tar_bytes.data()), tar_bytes.size()),
                true);
            const std::string bad_digest =
                netdisk::service::http::contentDigest(std::string(32, '\xAA'));
            const std::vector<std::pair<std::string, std::string>> tr{
                {"content-digest", bad_digest},
            };
            st->submitTrailers(tr);
            const auto resp = co_await st->asyncReadHeaders();
            require(resp.status_code_ == 422U, "Tampered Content-Digest trailer must return 422");
        }
        {
            h3::Headers hdrs = auth_hdr;
            hdrs.emplace_back("content-type", "application/octet-stream");
            hdrs.emplace_back("trailer", "content-digest");
            hdrs.emplace_back(
                "netdisk-archive-directory",
                netdisk::utils::url::encodeBase64((root / "extract_ok").string()).value());
            hdrs.emplace_back("netdisk-archive-method", "tar");
            auto st = session->openStreamingStream("POST", authority,
                                                   "/service/file/upload/archive", hdrs, true);
            co_await st->asyncWriteData(
                std::span(reinterpret_cast<const std::byte*>(tar_bytes.data()), tar_bytes.size()),
                true);
            const std::vector<std::pair<std::string, std::string>> tr{
                {"content-digest", tar_digest},
            };
            st->submitTrailers(tr);
            const auto resp = co_await st->asyncReadHeaders();
            require(resp.status_code_ == 200U, "Valid HTTP/3 archive upload must return 200");
            const auto body = co_await readAll(st);
            require(json::parse(body).at("state") == "COMMITTED", "Archive receipt not COMMITTED");
            std::ifstream check(root / "extract_ok" / "hello.txt", std::ios::binary);
            std::string extracted((std::istreambuf_iterator<char>(check)), {});
            require(extracted == "h3-archive-ok", "Extracted file content mismatch");
        }

        // 5. File query / info / listFiles / checkFileExists / search
        {
            const std::string pjson = json::serialize(json::object{
                {"path", (root / "files").string()}
            });
            const auto [lr, lb] = co_await doReq("POST", "/service/file/list", auth_json, pjson);
            require(lr.status_code_ == 200U && lb.find("sample.txt") != std::string::npos,
                    "POST /service/file/list failed");
            const std::string ijson = json::serialize(json::object{
                {"path", sample.string()}
            });
            const auto [ir, ib] = co_await doReq("POST", "/service/file/info", auth_json, ijson);
            require(ir.status_code_ == 200U && ib.find("sample.txt") != std::string::npos,
                    "POST /service/file/info failed");
            const auto [cr, cb] =
                co_await doReq("POST", "/service/file/checkFileExists", auth_json, ijson);
            require(cr.status_code_ == 200U && cb == "true", "checkFileExists failed");
            const auto [lfr, lfb] =
                co_await doReq("POST", "/service/file/listFiles", auth_json, pjson);
            require(lfr.status_code_ == 200U && lfb.find("sample.txt") != std::string::npos,
                    "listFiles failed");
            const std::string sjson = json::serialize(json::object{
                {"path", (root / "files").string()},
                {"name",                  "sample"}
            });
            const auto [sr, sb] = co_await doReq("POST", "/service/file/search", auth_json, sjson);
            require(sr.status_code_ == 200U && sb.find("sample.txt") != std::string::npos,
                    "search failed");
        }

        // 6. Batch download create/list/item(GET+HEAD)/revoke
        {
            const std::string bjson = json::serialize(json::object{
                {"path", (root / "files").string()}
            });
            const auto [cr, cb] =
                co_await doReq("POST", "/service/file/batchDownload/create", auth_json, bjson);
            require(cr.status_code_ == 200U, "batchDownload/create failed");
            const auto created = json::parse(cb);
            const std::string batch_id(created.at("batchId").as_string());
            const auto& first_item = created.at("items").as_array().at(0);
            const std::string item_path = "/service/file/batchDownload/item/" +
                                          std::string(first_item.at("name").as_string()) +
                                          "?key=" + std::string(first_item.at("key").as_string());
            const auto [hr, hb] = co_await doReq("HEAD", item_path, {});
            require(hr.status_code_ == 200U && hb.empty(), "batchDownload HEAD failed");
            const auto [gr, gb] = co_await doReq("GET", item_path, {});
            require(gr.status_code_ == 200U && !gb.empty(), "batchDownload GET failed");
            const auto [lr, lb] =
                co_await doReq("POST", "/service/file/batchDownload/list", auth_json, "{}");
            require(lr.status_code_ == 200U && lb.find(batch_id) != std::string::npos,
                    "batchDownload/list failed");
            const auto [rr, rb] =
                co_await doReq("POST", "/service/file/batchDownload/revoke", auth_json,
                               json::serialize(json::object{
                                   {"batchId", batch_id}
            }));
            require(rr.status_code_ == 200U, "batchDownload/revoke failed");
        }

        // 7. Browser download ticket prepare -> save (shared FileDownloads / ArchiveTickets)
        {
            const std::string fjson = json::serialize(json::object{
                {"path", sample.string()}
            });
            const auto [pr, pb] =
                co_await doReq("POST", "/service/file/download/prepare", auth_json, fjson);
            require(pr.status_code_ == 200U, "file/download/prepare failed");
            const std::string id(json::parse(pb).at("downloadId").as_string());
            const std::string set_cookie(pr.header("set-cookie"));
            const std::string cookie = set_cookie.substr(0, set_cookie.find(';'));
            const auto [sr, sb] = co_await doReq("GET", "/service/file/download/save/" + id,
                                                 {
                                                     {"cookie", cookie}
            });
            require(sr.status_code_ == 200U && sb == "phase2-route-payload",
                    "file/download/save over H3 failed");
        }
        {
            const std::string ajson = json::serialize(json::object{
                { "paths", json::array{sample.string()}},
                {"method",                        "tar"}
            });
            const auto [pr, pb] =
                co_await doReq("POST", "/service/file/download/archive/prepare", auth_json, ajson);
            require(pr.status_code_ == 200U, "archive/prepare failed");
            const std::string id(json::parse(pb).at("downloadId").as_string());
            const std::string set_cookie(pr.header("set-cookie"));
            const std::string cookie = set_cookie.substr(0, set_cookie.find(';'));
            const auto [sr, sb] =
                co_await doReq("POST", "/service/file/download/archive/save?id=" + id,
                               {
                                   {"cookie",                 cookie},
                                   {"origin", "https://" + authority}
            });
            require(sr.status_code_ == 200U && sb.find("phase2-route-payload") != std::string::npos,
                    "archive/save over H3 failed");
        }

        // 8. WebSocket ticket, sockjs info, server/status (503 without tasks), logout
        {
            const auto [wr, wb] =
                co_await doReq("POST", "/service/websocket/ticket", auth_json, "{}");
            require(wr.status_code_ == 200U, "websocket/ticket failed");
            const auto [ir, ib] =
                co_await doReq("GET", "/webSocket/downloadAndExtract/info", auth_hdr);
            require(ir.status_code_ == 200U && ib.find("websocket") != std::string::npos,
                    "sockjsInfo failed");
            const auto [ssr, ssb] = co_await doReq("GET", "/service/server/status", auth_hdr);
            require(ssr.status_code_ == 503U, "server/status without monitor should be 503");
            const auto [lor, lob] =
                co_await doReq("POST", "/service/session/logout", auth_json, "{}");
            require(lor.status_code_ == 200U && json::parse(lob).at("logoutStatus") == "success",
                    "session/logout over H3 failed");
        }

        session->close();
        session.reset();
        std::cout
            << "PASS Phase 2B HTTP/3 routes, CORS, archive trailer/TE checks, shared tickets\n";
    }

    auto testClosedStreamWindowRelease() -> cobalt::task<void>
    {
        const auto good = generateSelfSignedCert("IP:127.0.0.1");
        const auto ca_path = std::filesystem::temp_directory_path() / "netdisk_h3_winrel_ca.pem";
        const boost::scope::scope_exit remove_ca(
            [&]
            {
                std::error_code e;
                std::filesystem::remove(ca_path, e);
            });
        const auto trust = makeTrustStore(good.cert_pem_, ca_path);

        asio::io_context io;
        netdisk::core::work::WorkManager workers(io.get_executor(), {});
        netdisk::core::http::Config config(8443, 1, nullptr, nullptr, nullptr, workers);
        const std::string big_14m(14UZ * 1024UZ * 1024UZ, 'W');
        const std::string tail_2m(2UZ * 1024UZ * 1024UZ, 'T');

        h3::Server server(io.get_executor(), config,
                          {.max_udp_payload_ = 16384UZ, .uso_mode_ = "auto", .uso_latch_ = true});
        server.setAuthorizationHandler(
            [](const h3::Request&, netdisk::core::http::Config&, std::int64_t& owner)
            {
                owner = 1;
                return true;
            });
        server.addHandler("GET", "/big14m",
                          [&](h3::ResponseStream& resp, const h3::Request&,
                              const boost::urls::matches&, netdisk::core::http::Config&,
                              std::uint64_t) -> cobalt::task<void>
                          {
                              resp.sendStaticBody(200U, "application/octet-stream", big_14m);
                              co_return;
                          });
        server.addHandler("GET", "/tail2m",
                          [&](h3::ResponseStream& resp, const h3::Request&,
                              const boost::urls::matches&, netdisk::core::http::Config&,
                              std::uint64_t) -> cobalt::task<void>
                          {
                              resp.sendStaticBody(200U, "application/octet-stream", tail_2m);
                              co_return;
                          });
        server.initSSL(good.cert_pem_, good.key_pem_);
        server.prepare({asio::ip::make_address("127.0.0.1"), 0});
        const std::uint16_t port = server.port();
        server.start([](std::exception_ptr) {});
        std::jthread server_thread([&] { io.run(); });
        std::shared_ptr<h3::ClientSession> session;
        const boost::scope::scope_exit stop_all(
            [&]
            {
                if (session)
                    session->close();
                server.requestStop(std::chrono::steady_clock::now() + std::chrono::seconds(2));
                workers.requestStop();
                if (server_thread.joinable())
                    server_thread.join();
                workers.join();
            });

        const auto ex = co_await cobalt::this_coro::executor;
        const asio::ip::udp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
        session = co_await h3::ClientSession::connect(ex, ep, "127.0.0.1",
                                                      {.verify_peer_ = true, .trust_ = trust},
                                                      std::chrono::seconds(5), {}, 16384UZ);

        // Close 6 unread 14 MiB streams (84 MiB total, > 32 MiB conn window & > 8 MiB hold each).
        for (int i = 0; i < 6; ++i)
        {
            auto st = session->openStream("GET", "127.0.0.1", "/big14m", {});
            const auto hdr = co_await st->asyncReadHeaders();
            require(hdr.status_code_ == 200U, "big14m status mismatch");
            asio::steady_timer t(ex);
            t.expires_after(std::chrono::milliseconds(150));
            co_await t.async_wait(cobalt::use_op);
            st->close();
        }
        auto tail = session->openStream("GET", "127.0.0.1", "/tail2m", {});
        const auto thdr = co_await tail->asyncReadHeaders();
        require(thdr.status_code_ == 200U, "tail2m status mismatch");
        const auto tbody = co_await readAll(tail);
        require(tbody == tail_2m, "tail2m body mismatch after closed-stream window release");
        session->close();
        session.reset();
        std::cout << "PASS HTTP/3 closed-stream connection window release (> 32 MiB)\n";
    }
} // namespace

auto main(int argc, char** argv) -> int
{
    try
    {
        if (argc == 5 && std::string_view(argv[1]) == "--fault")
            return runHttp3FaultServer(argv[2], argv[3], argv[4]);
        const bool soak = argc == 2 && std::string_view(argv[1]) == "--soak";
        const auto cert = generateSelfSignedCert("IP:127.0.0.1");
        const auto ca =
            std::filesystem::temp_directory_path() /
            ("netdisk-h3-lifecycle-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".pem");
        boost::scope::scope_exit cleanup(
            [&]
            {
                std::error_code ec;
                std::filesystem::remove(ca, ec);
            });
        const auto trust = makeTrustStore(cert.cert_pem_, ca);
        if (soak)
        {
            cobalt::run(testHttp3Lifecycle(cert.cert_pem_, cert.key_pem_, trust, 4, true));
            return 0;
        }
        for (unsigned limit : {1U, 2U, 4U, 8U})
            cobalt::run(testHttp3Lifecycle(cert.cert_pem_, cert.key_pem_, trust, limit, false));
        testStringUtils();
        testAltSvcParser();
        testByteRingBuffer();
        testStreamSendRing();
        testUsoState();
        testLegacyDownloadSchemaMigration();
        cobalt::run(testLoopbackRoundTrip());
        cobalt::run(testPhase2Primitives());
        cobalt::run(testPhase2Routes());
        cobalt::run(testClosedStreamWindowRelease());
        std::cout << "All HTTP/3 unit tests passed\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "HTTP/3 test failed: " << e.what() << '\n';
        return 1;
    }
}
