#include "netdisk-cpp/service/http/DownloadClient.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/FileDelta.hpp"
#include "netdisk-cpp/utils/ssl/DirectTlsLease.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <cstring>
#include <limits>
#include <tuple>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/read.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace
    {
        namespace tx = service::transfer;
        namespace asio = boost::asio;
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;
        using Response = wire::response<wire::buffer_body>;
        constexpr std::size_t download_tls_input_bytes = 64UZ * 1024;
        constexpr std::size_t download_direct_tls_input_bytes = 256UZ * 1024;
        constexpr std::size_t parallel_direct_tls_input_bytes = 516UZ * 1024;
        constexpr std::size_t download_direct_tls_output_bytes = 17UZ * 1024;

        auto validate(const Response& head, const repository::DownloadRecord& record,
                      std::uint64_t start, std::uint64_t end) -> std::uint64_t
        {
            const auto status = head.result_int();
            if (status == 412 || (status == 416 && !record.version_.empty()))
                throw tx::FileChanged{};
            if (status == 502 || status == 503 || status == 504)
                throw tx::DownloadRetryable("HTTPS service unavailable");
            const auto first = end ? start : record.confirmed_;
            if (status != (first || end ? 206U : 200U))
                throw std::runtime_error("Unexpected HTTP status " + std::to_string(status));
            if (head.count(wire::field::content_length) != 1 || head.chunked() ||
                head.count(wire::field::content_encoding) ||
                head.count(wire::field::content_range) != (first || end ? 1U : 0U) ||
                head.count("Netdisk-File-Version") > 1)
                throw std::runtime_error("Invalid HTTP download headers");
            const auto version = head["Netdisk-File-Version"];
            if (head.count("Netdisk-File-Version") && version.empty())
                throw std::runtime_error("Empty file version");
            if (version.empty())
            {
                // A legacy server appends the archive extension to the alias for directories.
                if (!record.version_.empty() || head.count(wire::field::content_disposition) != 1 ||
                    head[wire::field::content_disposition] !=
                        "attachment; " + utils::url::encodeContentDispositionFileName(
                                             "netdisk-file", "netdisk-file"))
                    throw std::runtime_error("Expected a regular file download");
            }
            if (!first && !end)
                return 0;
            if (record.size_ <= first || head[wire::field::content_range] !=
                                             "bytes " + std::to_string(first) + "-" +
                                                 std::to_string((end ? end : record.size_) - 1) +
                                                 "/" + std::to_string(record.size_))
                throw std::runtime_error("Mismatched Content-Range");
            return first;
        }

        struct DownloadPeer
        {
                const std::string& token_;
                utils::ssl::ClientTLS tls_;
                bool reuse_{};
                const std::size_t input_bytes_;
                std::unique_ptr<TransferConnection> connection_{};
                using Lease =
                    utils::ssl::DirectTlsLease<utils::ssl::ClientTLS::Stream::next_layer_type>;
                std::optional<Lease> lease_{};
                cobalt::executor pool_executor_{};
                core::http::PoolKey pool_key_{};
                std::stop_token pool_stop_{};
                bool is_64k_bio_{false};
                bool poolable_{false};

                DownloadPeer(const std::string& token, utils::ssl::ClientTLS tls,
                             bool reuse = false,
                             std::size_t input_bytes = download_direct_tls_input_bytes)
                    : token_(token), tls_(std::move(tls)), reuse_(reuse), input_bytes_(input_bytes)
                {
                }

                DownloadPeer(const DownloadPeer&) = delete;
                auto operator=(const DownloadPeer&) -> DownloadPeer& = delete;
                DownloadPeer(DownloadPeer&&) = delete;
                auto operator=(DownloadPeer&&) -> DownloadPeer& = delete;

                ~DownloadPeer()
                {
                    const bool clean_bio = !lease_ || lease_->restore();
                    lease_.reset();
                    if (poolable_ && clean_bio && connection_ && pool_executor_ &&
                        !pool_stop_.stop_requested())
                    {
                        try
                        {
                            if (!is_64k_bio_)
                            {
                                (void)utils::ssl::swapTlsBuffers(connection_->stream(),
                                                                 download_tls_input_bytes, 0);
                                is_64k_bio_ = true;
                            }
                            core::http::ConnectionPool::put(pool_executor_, std::move(pool_key_),
                                                            connection_->releaseStream());
                        }
                        catch (...)
                        {
                        }
                    }
                    connection_.reset();
                }

                auto calculate(const client::ClientOptions& options, bool preview,
                               const tx::FileDeltaQuery& query) -> cobalt::task<tx::FileDeltaReply>
                {
                    const auto ex = co_await cobalt::this_coro::executor;
                    const auto origin = boost::urls::parse_uri(options.server_).value();
                    try
                    {
                        TransferConnection link(ex, tls_, origin.authority(), options.stop_);
                        co_await link.connect(true, options.outbound_);
                        boost::beast::flat_buffer input;
                        auto fetch = [&](bool caps) -> cobalt::task<std::string>
                        {
                            wire::request<wire::string_body> req(
                                caps ? wire::verb::get : wire::verb::post,
                                caps ? "/service/capabilities"
                                     : "/service/file/download/delta/plan",
                                11);
                            req.set(wire::field::host, origin.encoded_authority());
                            req.set("username", options.username_);
                            req.set("Token", token_);
                            if (!caps)
                            {
                                req.set(wire::field::content_type, "application/octet-stream");
                                if (preview)
                                    req.set("Netdisk-Delta-Preflight", "1");
                                req.body() = delta::encode(query);
                                req.prepare_payload();
                            }
                            co_await wire::async_write(link.stream(), req, cobalt::use_op);
                            wire::response_parser<wire::string_body> p;
                            p.body_limit(caps ? 512U * 1024 : 2100U * 1024);
                            co_await wire::async_read(link.stream(), input, p, cobalt::use_op);
                            if (p.get().result_int() == 409)
                                throw tx::FileChanged{};
                            if (p.get().result_int() != 200)
                                throw std::runtime_error("HTTPS file delta unavailable");
                            co_return std::move(p.get().body());
                        };
                        auto info = boost::json::parse(co_await fetch(true));
                        if (preview)
                        {
                            auto cap = info.try_at("deltaPreflight");
                            if (!cap || cap->at("version") != 1 || cap->at("fileDownload") != true)
                                throw std::runtime_error("PEER_UNSUPPORTED");
                        }
                        auto d = info.try_at("fileDelta");
                        if (!d || d->at("version") != 1 || d->at("download") != true ||
                            d->at("strongAlgorithm") != "sha256" ||
                            d->at("weakAlgorithm") != "rollsum32")
                            throw std::runtime_error("File delta unavailable");
                        auto raw = co_await fetch(false);
                        if (!preview)
                            co_return delta::reply(raw);
                        std::string_view data(raw);
                        auto scanned = delta::integer(data);
                        auto reason = delta::take(data, delta::integer(data));
                        auto reply = delta::reply(data);
                        reply.reason_ = reason;
                        reply.scanned_ = scanned;
                        reply.exchange_ = raw.size() + 24 + query.signatures_.size() +
                                          query.path_.size() + query.version_.size();
                        co_return reply;
                    }
                    catch (const boost::system::system_error&)
                    {
                        throw tx::DownloadRetryable("Interrupted delta plan");
                    }
                }
                auto plan(tx::DownloadTransfer& x, const tx::FileDeltaQuery& query)
                    -> cobalt::task<tx::FileDeltaReply>
                {
                    return calculate(x.options_, false, query);
                }
                auto receive(tx::DownloadTransfer& x) -> cobalt::task<void>
                {
                    const auto& record = x.sink_.record();
                    const auto ex = co_await cobalt::this_coro::executor;
                    const auto origin = boost::urls::parse_uri(x.options_.server_).value();
                    boost::urls::url target("/service/file/download");
                    const auto path = utils::url::encodeBase64(record.remote_).value();
                    target.params().append({"path", path});
                    target.params().append({"alias", "netdisk-file"});
                    wire::request<wire::empty_body> request(wire::verb::get, target.buffer(), 11);
                    request.set(wire::field::host, origin.encoded_authority());
                    request.set("username", x.options_.username_);
                    request.set("Token", token_);
                    request.set("Netdisk-Download", "file-v1");
                    request.keep_alive(reuse_);
                    if (!record.version_.empty())
                        request.set("Netdisk-If-Version", record.version_);
                    if (x.range_end_)
                        request.set(wire::field::range, "bytes=" + std::to_string(x.range_start_) +
                                                            "-" + std::to_string(x.range_end_ - 1));
                    else if (record.confirmed_)
                        request.set(wire::field::range,
                                    "bytes=" + std::to_string(record.confirmed_) + "-");

                    const auto pool_key =
                        reuse_ ? makePoolKey(origin.authority(), x.options_.outbound_,
                                             x.options_.trust_, download_tls_input_bytes, 0)
                               : core::http::PoolKey{};
                    for (bool retry = true;; retry = false)
                    {
                        bool reused = connection_ != nullptr;
                        poolable_ = false;
                        boost::beast::flat_buffer input;
                        wire::response_parser<wire::buffer_body> parser;
                        parser.body_limit(std::numeric_limits<std::int64_t>::max());
                        try
                        {
                            if (!connection_)
                            {
                                if (reuse_)
                                {
                                    if (auto pooled =
                                            core::http::ConnectionPool::take(ex, pool_key))
                                    {
                                        connection_ = std::make_unique<TransferConnection>(
                                            ex, std::move(pooled), origin.authority(),
                                            x.options_.stop_);
                                        reused = true;
                                        is_64k_bio_ = true;
                                    }
                                }
                                if (!connection_)
                                {
                                    connection_ = std::make_unique<TransferConnection>(
                                        ex, tls_, origin.authority(), x.options_.stop_);
                                    co_await connection_->connect(true, x.options_.outbound_);
                                    // Skip 64 KiB Asio BIO swap when DirectTlsLease takes over.
                                    is_64k_bio_ = false;
                                }
                            }
                            auto& socket = connection_->stream();
                            if (!lease_)
                            {
                                if (auto next = Lease::tryAcquire(socket, input_bytes_,
                                                                  download_direct_tls_output_bytes))
                                {
                                    lease_.emplace(std::move(*next));
                                }
                            }
                            if (lease_)
                            {
                                std::string raw_req;
                                raw_req.reserve(512);
                                raw_req += "GET ";
                                raw_req += target.buffer();
                                raw_req += " HTTP/1.1\r\n";
                                for (const auto& field : request)
                                {
                                    raw_req += field.name_string();
                                    raw_req += ": ";
                                    raw_req += field.value();
                                    raw_req += "\r\n";
                                }
                                raw_req += "\r\n";
                                co_await lease_->writeAll(raw_req.data(), raw_req.size());
                                co_await lease_->readHeader(input, parser);
                            }
                            else
                            {
                                if (!is_64k_bio_)
                                {
                                    (void)utils::ssl::swapTlsBuffers(socket,
                                                                     download_tls_input_bytes, 0);
                                    is_64k_bio_ = true;
                                }
                                co_await wire::async_write(socket, request, cobalt::use_op);
                                co_await wire::async_read_header(socket, input, parser,
                                                                 cobalt::use_op);
                            }
                            auto& response = parser.get();
                            const auto first =
                                validate(response, record, x.range_start_, x.range_end_);
                            const auto length = parser.content_length().value();
                            const std::string version(response["Netdisk-File-Version"]);
                            co_await x.begin(first || x.range_end_ ? record.size_ : length, first,
                                             length, version);
                            tx::DownloadPipe pipe(x);
                            std::uint64_t next_offset = x.sink_.received();
                            std::exception_ptr loop_error;
                            try
                            {
                                // validate() requires an identity-encoded fixed Content-Length.
                                std::uint64_t remaining = length;
                                while (remaining)
                                {
                                    auto block = pipe.takeBuffer(tx::chunk_bytes);
                                    const auto want = static_cast<std::size_t>(
                                        std::min<std::uint64_t>(remaining, block.size()));
                                    std::size_t got = 0;
                                    if (input.size())
                                    {
                                        const auto take = std::min(want, input.size());
                                        std::memcpy(block.data(), input.data().data(), take);
                                        input.consume(take);
                                        got = take;
                                    }
                                    if (got < want)
                                    {
                                        boost::system::error_code error;
                                        std::size_t read_bytes = 0;
                                        if (lease_)
                                        {
                                            std::tie(error, read_bytes) =
                                                co_await lease_->readExact(block.data() + got,
                                                                           want - got);
                                        }
                                        else
                                        {
                                            std::tie(error, read_bytes) = co_await asio::async_read(
                                                socket,
                                                asio::buffer(block.data() + got, want - got),
                                                asio::as_tuple(cobalt::use_op));
                                        }
                                        if (error)
                                            throw boost::system::system_error(error);
                                        got += read_bytes;
                                    }
                                    if (!got)
                                        throw std::runtime_error("Empty download read");
                                    block.resize(got);
                                    remaining -= got;
                                    co_await pipe.push(next_offset, std::move(block));
                                    next_offset += got;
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
                            const bool keep = reuse_ && response.keep_alive() && !input.size() &&
                                              x.sink_.received() == first + length &&
                                              !x.options_.stop_.stop_requested();
                            if (keep && lease_ && lease_->isClean())
                            {
                                // Keep DirectTlsLease active on this lane; ~DownloadPeer() restores
                                // and returns the connection to ConnectionPool when the lane ends.
                                pool_executor_ = ex;
                                pool_key_ = pool_key;
                                pool_stop_ = x.options_.stop_;
                                poolable_ = true;
                                co_return;
                            }
                            const bool clean_bio = !lease_ || lease_->restore();
                            lease_.reset();
                            if (keep && clean_bio)
                            {
                                if (!is_64k_bio_)
                                {
                                    (void)utils::ssl::swapTlsBuffers(connection_->stream(),
                                                                     download_tls_input_bytes, 0);
                                    is_64k_bio_ = true;
                                }
                                core::http::ConnectionPool::put(ex, pool_key,
                                                                connection_->releaseStream());
                            }
                            connection_.reset();
                            is_64k_bio_ = false;
                            co_return;
                        }
                        catch (const boost::system::system_error& e)
                        {
                            lease_.reset();
                            connection_.reset();
                            is_64k_bio_ = false;
                            poolable_ = false;
                            const auto ec = e.code();
                            if (retry && reused && !parser.got_some() && !input.size() &&
                                idleDisconnect(ec) && !x.options_.stop_.stop_requested())
                                continue;
                            if (idleDisconnect(ec) || ec == asio::error::connection_refused ||
                                ec == asio::error::timed_out || ec == wire::error::partial_message)
                                throw tx::DownloadRetryable("Interrupted HTTPS download");
                            throw;
                        }
                        catch (...)
                        {
                            lease_.reset();
                            connection_.reset();
                            is_64k_bio_ = false;
                            poolable_ = false;
                            throw;
                        }
                    }
                }
        };
    } // namespace
    auto inspectFilePlan(const client::ClientOptions& options, const std::string& token,
                         const transfer::FileDeltaQuery& query)
        -> boost::cobalt::task<transfer::FileDeltaReply>
    {
        DownloadPeer peer{token, utils::ssl::ClientTLS(true, options.trust_)};
        co_return co_await peer.calculate(options, true, query);
    }
    struct DownloadSession : DownloadPeer
    {
            DownloadSession(const client::ClientOptions& options, const std::string& token,
                            bool reuse, std::size_t input_bytes)
                : DownloadPeer{token, utils::ssl::ClientTLS(true, options.trust_), reuse,
                               input_bytes}
            {
            }
    };

    auto download(tx::DownloadTransfer& x, const std::string& token,
                  std::shared_ptr<DownloadSession>& session, bool reuse, bool parallel)
        -> cobalt::task<client::DownloadResult>
    {
        const auto bytes = parallel && !x.options_.limit_.value_or(0) && !x.options_.flow_.limited()
                               ? parallel_direct_tls_input_bytes
                               : download_direct_tls_input_bytes;
        // A lane can keep its direct BIO between files. Restore it before changing capacity.
        if (session && session->input_bytes_ != bytes)
            session.reset();
        if (!session)
            session = std::make_shared<DownloadSession>(x.options_, token, reuse, bytes);
        auto result =
            co_await tx::runDownload(pro::make_proxy_view<tx::DownloadTransport>(*session), x);
        if (!session->connection_)
            session.reset();
        co_return result;
    }
} // namespace netdisk::service::http
