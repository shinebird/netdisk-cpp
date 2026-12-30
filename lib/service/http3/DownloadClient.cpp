#include "netdisk-cpp/service/http3/DownloadClient.hpp"
#include "../http/TransferConnection.hpp"
#include "DownloadSession.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/FileDelta.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    namespace
    {
        namespace tx = service::transfer;
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;

        auto validateHeaders(const core::http3::ResponseHeaders& head,
                             const repository::DownloadRecord& record, std::uint64_t start,
                             std::uint64_t end) -> std::pair<std::uint64_t, std::uint64_t>
        {
            const auto status = head.status_code_;
            if (status == 412U || (status == 416U && !record.version_.empty()))
                throw tx::FileChanged{};
            if (status == 502U || status == 503U || status == 504U)
                throw tx::DownloadRetryable("HTTP/3 service unavailable");
            const auto first = end ? start : record.confirmed_;
            if (status != (first || end ? 206U : 200U))
                throw std::runtime_error("Unexpected HTTP/3 status " + std::to_string(status));
            if (head.headerCount("content-length") != 1UZ ||
                head.headerCount("content-encoding") != 0UZ ||
                head.headerCount("content-range") != (first || end ? 1UZ : 0UZ) ||
                head.headerCount("netdisk-file-version") > 1UZ)
                throw std::runtime_error("Invalid HTTP/3 download headers");
            const auto length = utils::string::parseUint64(head.header("content-length"));
            if (!length)
                throw std::runtime_error("Invalid HTTP/3 Content-Length");
            const auto version = head.header("netdisk-file-version");
            if (head.headerCount("netdisk-file-version") != 0UZ && version.empty())
                throw std::runtime_error("Empty file version");
            if (version.empty())
            {
                if (!record.version_.empty() || head.headerCount("content-disposition") != 1UZ ||
                    head.header("content-disposition") !=
                        "attachment; " + utils::url::encodeContentDispositionFileName(
                                             "netdisk-file", "netdisk-file"))
                    throw std::runtime_error("Expected a regular file download");
            }
            if (!first && !end)
                return {0ULL, *length};
            const std::string expected_range = "bytes " + std::to_string(first) + "-" +
                                               std::to_string((end ? end : record.size_) - 1) +
                                               "/" + std::to_string(record.size_);
            if (record.size_ <= first || head.header("content-range") != expected_range)
                throw std::runtime_error("Mismatched Content-Range");
            return {first, *length};
        }

        struct DownloadPeer
        {
                const std::string& token_;
                std::shared_ptr<DownloadSession>& session_;
                std::uint16_t port_;
                bool reuse_;
                Attempt& attempt_;

                auto plan(tx::DownloadTransfer& x, const tx::FileDeltaQuery& query)
                    -> cobalt::task<tx::FileDeltaReply>
                {
                    namespace delta = service::http::delta;
                    const auto origin = boost::urls::parse_uri(x.options_.server_).value();
                    std::vector<std::pair<std::string, std::string>> headers{
                        {"username", x.options_.username_},
                        {   "token",               token_},
                    };
                    std::shared_ptr<core::http3::ClientSession> conn;
                    try
                    {
                        conn = co_await session_->ensureConnected(x.options_, port_);
                        auto read_all = [&](core::http3::ClientStreamHandle& st,
                                            std::size_t limit) -> cobalt::task<std::string>
                        {
                            std::string out;
                            std::array<std::byte, 64UZ * 1024UZ> buf{};
                            while (true)
                            {
                                const std::size_t got =
                                    co_await st.asyncReadData(buf, x.options_.stop_);
                                if (got == 0UZ)
                                    break;
                                if (out.size() + got > limit)
                                    throw std::runtime_error("HTTP/3 delta response too large");
                                out.append(reinterpret_cast<const char*>(buf.data()), got);
                            }
                            co_return out;
                        };
                        auto caps_stream = conn->openStream("GET", origin.encoded_authority(),
                                                            "/service/capabilities", headers);
                        const auto caps_resp =
                            co_await caps_stream->asyncReadHeaders(x.options_.stop_);
                        if (caps_resp.status_code_ != 200U)
                            attempt_.response_started_ = true;
                        const auto caps_body = co_await read_all(*caps_stream, 512UZ * 1024UZ);
                        caps_stream->close();
                        if (caps_resp.status_code_ == 409U)
                            throw tx::FileChanged{};
                        if (caps_resp.status_code_ != 200U)
                            throw std::runtime_error("HTTP/3 file delta unavailable");
                        const auto info = boost::json::parse(caps_body);
                        const auto d = info.try_at("fileDelta");
                        if (!d || d->at("version") != 1 || d->at("download") != true ||
                            d->at("strongAlgorithm") != "sha256" ||
                            d->at("weakAlgorithm") != "rollsum32")
                            throw std::runtime_error("File delta unavailable");

                        std::string body = delta::encode(query);
                        auto plan_headers = headers;
                        plan_headers.emplace_back("content-type", "application/octet-stream");
                        plan_headers.emplace_back("content-length", std::to_string(body.size()));
                        conn = co_await session_->ensureConnected(x.options_, port_);
                        auto stream = conn->openStream("POST", origin.encoded_authority(),
                                                       "/service/file/download/delta/plan",
                                                       plan_headers, std::move(body));
                        const auto resp = co_await stream->asyncReadHeaders(x.options_.stop_);
                        attempt_.response_started_ = true;
                        const auto raw = co_await read_all(*stream, 2100UZ * 1024UZ);
                        stream->close();
                        if (resp.status_code_ == 409U)
                            throw tx::FileChanged{};
                        if (resp.status_code_ != 200U)
                            throw std::runtime_error("HTTP/3 file delta unavailable");
                        co_return delta::reply(raw);
                    }
                    catch (const tx::FileChanged&)
                    {
                        throw;
                    }
                    catch (const core::http3::Failure& failure)
                    {
                        if (failure.unavailable() && attempt_.response_started_)
                            throw tx::DownloadRetryable("Interrupted HTTP/3 delta plan");
                        throw;
                    }
                }

                auto receive(tx::DownloadTransfer& x) -> cobalt::task<void>
                {
                    const auto& record = x.sink_.record();
                    const auto origin = boost::urls::parse_uri(x.options_.server_).value();
                    boost::urls::url target("/service/file/download");
                    const auto path = utils::url::encodeBase64(record.remote_).value();
                    target.params().append({"path", path});
                    target.params().append({"alias", "netdisk-file"});

                    std::vector<std::pair<std::string, std::string>> headers;
                    headers.emplace_back("username", x.options_.username_);
                    headers.emplace_back("token", token_);
                    headers.emplace_back("netdisk-download", "file-v1");
                    if (!record.version_.empty())
                        headers.emplace_back("netdisk-if-version", record.version_);
                    if (x.range_end_)
                        headers.emplace_back("range", "bytes=" + std::to_string(x.range_start_) +
                                                          "-" + std::to_string(x.range_end_ - 1));
                    else if (record.confirmed_)
                        headers.emplace_back("range",
                                             "bytes=" + std::to_string(record.confirmed_) + "-");

                    for (bool retry = true;; retry = false)
                    {
                        bool reused = session_->reusable();
                        bool headers_received = false;
                        std::shared_ptr<core::http3::ClientSession> conn;
                        try
                        {
                            conn = co_await session_->ensureConnected(x.options_, port_);
                            auto stream = conn->openStream("GET", origin.encoded_authority(),
                                                           target.buffer(), headers);
                            const auto response =
                                co_await stream->asyncReadHeaders(x.options_.stop_);
                            headers_received = true;
                            attempt_.response_started_ = true;
                            const auto [first, length] =
                                validateHeaders(response, record, x.range_start_, x.range_end_);
                            const std::string version(response.header("netdisk-file-version"));
                            co_await x.begin(first || x.range_end_ ? record.size_ : length, first,
                                             length, version);
                            constexpr std::uint64_t large_chunk_min_rate =
                                32ULL * 1024ULL * 1024ULL;
                            const std::uint64_t eff_limit = x.options_.flow_.effectiveLimit();
                            const std::size_t read_chunk =
                                (eff_limit == 0ULL || eff_limit >= large_chunk_min_rate)
                                    ? (1024UZ * 1024UZ)
                                    : tx::chunk_bytes;
                            tx::DownloadPipe pipe(x, read_chunk);
                            std::uint64_t next_offset = x.sink_.received();
                            std::exception_ptr loop_error;
                            try
                            {
                                std::uint64_t remaining = length;
                                while (remaining > 0ULL)
                                {
                                    auto block = pipe.takeBuffer(read_chunk);
                                    const auto want = static_cast<std::size_t>(
                                        std::min<std::uint64_t>(remaining, block.size()));
                                    std::size_t filled = 0UZ;
                                    while (filled < want)
                                    {
                                        const std::size_t got = co_await stream->asyncReadData(
                                            std::span(
                                                reinterpret_cast<std::byte*>(block.data() + filled),
                                                want - filled),
                                            x.options_.stop_);
                                        if (got == 0UZ)
                                            throw tx::DownloadRetryable(
                                                "Incomplete HTTP/3 download");
                                        filled += got;
                                    }
                                    block.resize(filled);
                                    remaining -= filled;
                                    co_await pipe.push(next_offset, std::move(block));
                                    next_offset += filled;
                                }
                                co_await pipe.flush();
                            }
                            catch (...)
                            {
                                loop_error = std::current_exception();
                            }
                            if (loop_error)
                            {
                                try
                                {
                                    co_await pipe.flush();
                                }
                                catch (...)
                                {
                                }
                                std::rethrow_exception(loop_error);
                            }
                            stream->close();
                            if (!reuse_ || x.options_.stop_.stop_requested() || !conn->isAlive())
                                session_->invalidate(conn);
                            co_return;
                        }
                        catch (const core::http3::Failure& failure)
                        {
                            if (x.options_.stop_.stop_requested())
                                throw;
                            if (failure.scope() == core::http3::FailureScope::connection)
                                session_->invalidate(conn);
                            if (retry && !headers_received &&
                                (failure.kind() == core::http3::FailureKind::stream_rejected ||
                                 (reused && failure.unavailable())))
                                continue;
                            if (attempt_.response_started_ &&
                                (failure.unavailable() ||
                                 failure.kind() == core::http3::FailureKind::stream_reset))
                                throw tx::DownloadRetryable("Interrupted HTTP/3 download");
                            throw;
                        }
                    }
                }
        };
    } // namespace

    auto makeDownloadSession() -> std::shared_ptr<DownloadSession>
    {
        return std::make_shared<DownloadSession>();
    }

    auto discoverDownloadPort(const client::ClientOptions& options, const std::string& token,
                              std::shared_ptr<DownloadSession>& session)
        -> cobalt::task<std::optional<std::uint16_t>>
    {
        if (!session)
            session = std::make_shared<DownloadSession>();
        co_return co_await session->discover(options, token, false);
    }

    auto discoverPort(const client::ClientOptions& options, const std::string& token)
        -> cobalt::task<std::optional<std::uint16_t>>
    {
        if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
            co_return std::nullopt;
        if (options.http3_port_ != 0)
            co_return options.http3_port_;
        const auto ex = co_await cobalt::this_coro::executor;
        const auto origin = boost::urls::parse_uri(options.server_).value();
        const std::uint16_t origin_port =
            origin.has_port() ? origin.port_number() : static_cast<std::uint16_t>(443);
        utils::ssl::ClientTLS tls(true, options.trust_);
        service::http::TransferConnection link(ex, tls, origin.authority(), options.stop_);
        co_await link.connect(true, options.outbound_);
        wire::request<wire::empty_body> req(wire::verb::get, "/service/capabilities", 11);
        req.set(wire::field::host, origin.encoded_authority());
        req.set("username", options.username_);
        req.set("Token", token);
        co_await wire::async_write(link.stream(), req, cobalt::use_op);
        boost::beast::flat_buffer input;
        wire::response_parser<wire::string_body> parser;
        parser.body_limit(512U * 1024U);
        co_await wire::async_read(link.stream(), input, parser, cobalt::use_op);
        if (parser.get().result_int() == 404U)
            co_return std::nullopt;
        if (parser.get().result_int() != 200U)
            throw std::runtime_error("HTTP/3 discovery HTTP " +
                                     std::to_string(parser.get().result_int()));
        if (const auto alt = parser.get()[wire::field::alt_svc]; !alt.empty())
        {
            if (const auto hint = core::http3::parseAltSvcH3(alt, origin_port);
                hint && !hint->clear_ && hint->port_ != 0)
                co_return hint->port_;
        }
        boost::system::error_code ec;
        const auto json = boost::json::parse(parser.get().body(), ec);
        if (ec || !json.is_object())
            throw std::runtime_error("Invalid discovery response");
        const auto* h3 = json.as_object().if_contains("http3");
        if (!h3)
            co_return std::nullopt;
        if (!h3->is_object())
            throw std::runtime_error("Invalid HTTP/3 capability");
        const auto& obj = h3->as_object();
        const auto* ver = obj.if_contains("version");
        const auto* dl = obj.if_contains("download");
        const auto* port = obj.if_contains("port");
        if (!ver || !ver->is_int64())
            throw std::runtime_error("Invalid HTTP/3 version");
        if (ver->as_int64() != 1 || !dl || (dl->is_bool() && !dl->as_bool()))
            co_return std::nullopt;
        if (!dl->is_bool() || !port || !port->is_int64())
            throw std::runtime_error("Invalid HTTP/3 download capability");
        const auto pv = port->as_int64();
        if (pv <= 0 || pv > 65535)
            throw std::runtime_error("Invalid HTTP/3 port");
        co_return static_cast<std::uint16_t>(pv);
    }

    auto download(tx::DownloadTransfer& x, const std::string& token,
                  std::shared_ptr<DownloadSession>& session, bool reuse, std::uint16_t port,
                  Attempt& attempt) -> cobalt::task<client::DownloadResult>
    {
        if (!session)
            session = std::make_shared<DownloadSession>();
        DownloadPeer peer{token, session, port, reuse, attempt};
        auto result =
            co_await tx::runDownload(pro::make_proxy_view<tx::DownloadTransport>(peer), x);
        if (!reuse)
            session.reset();
        co_return result;
    }
} // namespace netdisk::service::http3
