#include "netdisk-cpp/service/http/ArchiveClient.hpp"
#include "ArchiveUrl.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/detail/ChunkedDecoder.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/TaskClient.hpp"
#include "netdisk-cpp/utils/ssl/DirectTlsLease.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#include <boost/asio/as_tuple.hpp>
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

        auto encode(const tx::ArchiveTransfer& x) -> std::string
        {
            if (x.input_.plan_)
                return boost::json::serialize(boost::json::object{
                    {"incremental", encodeTicket(x.input_.plan_->key_)}
                });
            boost::json::array paths;
            for (const auto& path : x.request_.paths_)
                paths.emplace_back(path);
            boost::json::object body{
                {"method", x.plan_.profile_->method_},
                { "codec",  x.plan_.profile_->codec_},
                { "level",            x.plan_.level_}
            };
            if (x.request_.base_path_)
                body["tree"] = boost::json::object{
                    {"basePath", *x.request_.base_path_},
                    {   "paths",       std::move(paths)}
                };
            else
                body["paths"] = std::move(paths);
            if (x.plan_.links_)
                body["preserveLinks"] = true;
            return boost::json::serialize(body);
        }
        void validate(const wire::response<wire::buffer_body>& response, tx::ArchiveTransfer& x)
        {
            if (response.result() != wire::status::ok)
                throw std::runtime_error("Archive download failed with HTTP status " +
                                         std::to_string(response.result_int()));

            if (x.input_.plan_ ? (response.count("Netdisk-Archive-Plan-SHA256") != 1 ||
                                  response["Netdisk-Archive-Plan-SHA256"] !=
                                      tx::hex(x.input_.plan_->key_.digest_))
                               : response.count("Netdisk-Archive-Plan-SHA256") != 0)
                throw std::runtime_error("Unexpected incremental plan");
            if (x.plan_.links_ ? response.count("Netdisk-Archive-Links") != 1 ||
                                     response["Netdisk-Archive-Links"] != "1"
                               : response.count("Netdisk-Archive-Links") != 0)
                throw std::runtime_error("Unexpected archive link mode");
            if (x.request_.base_path_ ? (response.count("Netdisk-Archive-Layout") != 1 ||
                                         response["Netdisk-Archive-Layout"] != "relative")
                                      : response.count("Netdisk-Archive-Layout") != 0)
                throw std::runtime_error("Unexpected archive layout");
            if (!response.chunked() || response.count(wire::field::transfer_encoding) != 1 ||
                response[wire::field::transfer_encoding] != "chunked" ||
                response.count(wire::field::content_length) ||
                response.count(wire::field::content_encoding) ||
                response.count(wire::field::content_range) ||
                response.count("Netdisk-Archive-Method") != 1 ||
                response.count("Netdisk-Archive-Codec") != 1 ||
                response.count("Netdisk-Archive-Level") != 1 ||
                response["Netdisk-Archive-Level"] != std::to_string(x.plan_.level_))
                throw std::runtime_error("Invalid HTTP archive response");
            x.accept(response["Netdisk-Archive-Method"], response["Netdisk-Archive-Codec"],
                     x.plan_.level_);
        }
        struct ArchivePeer
        {
                const std::string& token_;
                utils::ssl::ClientTLS tls_;
                tx::TaskSession* task_{};
                auto receive(tx::ArchiveTransfer& x) -> cobalt::task<void>
                {
                    const auto ex = co_await cobalt::this_coro::executor;
                    const auto origin = boost::urls::parse_uri(x.options_.server_).value();
                    wire::request<wire::string_body> request(wire::verb::post,
                                                             "/service/file/download/archive", 11);
                    request.set(wire::field::host, origin.encoded_authority());
                    request.set(wire::field::content_type, "application/json");
                    request.set("username", x.options_.username_);
                    request.set("Token", token_);
                    request.keep_alive(true);
                    request.body() = encode(x);
                    if (task_ || x.request_.base_path_ || x.plan_.links_)
                    {
                        const auto bytes = request.body().size();
                        if (bytes > tx::archive_request_bytes)
                            throw std::invalid_argument("Archive request too large");
                        const auto& profile = *x.plan_.profile_;
                        if (!co_await supportsArchiveDownload(
                                x.options_, token_, profile.method_, profile.codec_, x.plan_.level_,
                                x.request_.base_path_ ? x.request_.paths_.size() : 0, bytes,
                                x.plan_.links_))
                        {
                            if (task_)
                                task_->rejected_ = true;
                            throw std::runtime_error("Unsupported archive download");
                        }
                    }
                    request.prepare_payload();
                    constexpr std::size_t download_tls_input_bytes = 64UZ * 1024;
                    constexpr std::size_t direct_tls_input_bytes = 256UZ * 1024;
                    const auto pool_key =
                        makePoolKey(origin.authority(), x.options_.outbound_, x.options_.trust_,
                                    download_tls_input_bytes, 0);
                    auto pooled = core::http::ConnectionPool::take(ex, pool_key);
                    const bool reused = pooled != nullptr;
                    TransferConnection connection =
                        reused ? TransferConnection(ex, std::move(pooled), origin.authority(),
                                                    x.stop())
                               : TransferConnection(ex, tls_, origin.authority(), x.stop());
                    if (!reused)
                    {
                        co_await connection.connect(true, x.options_.outbound_);
                        (void)utils::ssl::swapTlsBuffers(connection.stream(),
                                                         download_tls_input_bytes, 0);
                    }
                    auto& socket = connection.stream();
                    co_await wire::async_write(socket, request, cobalt::use_op);
                    boost::beast::flat_buffer input;
                    wire::response_parser<wire::buffer_body> parser;
                    parser.body_limit(std::numeric_limits<std::uint64_t>::max());
                    using Lease =
                        utils::ssl::DirectTlsLease<utils::ssl::ClientTLS::Stream::next_layer_type>;
                    auto lease = Lease::tryAcquire(socket, direct_tls_input_bytes, 17UZ * 1024);
                    if (lease)
                        co_await lease->readHeader(input, parser);
                    else
                        co_await wire::async_read_header(socket, input, parser, cobalt::use_op);
                    if (task_ && parser.get().result_int() >= 400 &&
                        parser.get().result_int() < 500)
                        task_->rejected_ = true;
                    validate(parser.get(), x);
                    std::vector<char> block(tx::chunk_bytes);
                    if (lease)
                    {
                        core::http::detail::ChunkedDecoder decoder;
                        const std::string_view view(block.data(), block.size());
                        std::array<char, 256> hdr_buf{};
                        const std::string_view hdr_view(hdr_buf.data(), hdr_buf.size());
                        std::size_t hdr_pos = 0;
                        std::size_t hdr_end = 0;
                        std::size_t staged = 0;
                        const bool limited = x.options_.flow_.limited();
                        auto append_staged = [&](std::string_view data) -> cobalt::task<void>
                        {
                            while (!data.empty())
                            {
                                const auto take = std::min(data.size(), block.size() - staged);
                                std::ranges::copy(data.substr(0U, take),
                                                  block.begin() +
                                                      static_cast<std::ptrdiff_t>(staged));
                                staged += take;
                                data.remove_prefix(take);
                                if (staged == block.size() || limited)
                                {
                                    co_await x.write(x.received(), view.substr(0U, staged));
                                    staged = 0;
                                }
                            }
                        };
                        while (input.size() > 0U && !decoder.isDone())
                        {
                            const auto buf = input.data();
                            const std::string_view extra(static_cast<const char*>(buf.data()),
                                                         buf.size());
                            const auto step = decoder.consume(extra);
                            if (step.error_)
                                throw boost::system::system_error(step.error_);
                            if (!step.payload_.empty())
                                co_await append_staged(step.payload_);
                            input.consume(step.consumed_);
                            if (!step.consumed_ && !decoder.isDone())
                                throw std::runtime_error("Archive decoder stalled");
                        }
                        while (!decoder.isDone())
                        {
                            if (x.stop().stop_requested())
                                throw std::runtime_error("Archive stopped");
                            if (hdr_pos < hdr_end)
                            {
                                const auto step =
                                    decoder.consume(hdr_view.substr(hdr_pos, hdr_end - hdr_pos));
                                hdr_pos += step.consumed_;
                                if (step.error_)
                                    throw boost::system::system_error(step.error_);
                                if (!step.payload_.empty())
                                    co_await append_staged(step.payload_);
                                else if (!step.consumed_ && !decoder.isDone())
                                    throw std::runtime_error("Archive decoder stalled");
                            }
                            else if (decoder.inBody())
                            {
                                const auto space = block.size() - staged;
                                const auto want = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(space, decoder.remaining()));
                                auto [ec, n] =
                                    limited
                                        ? co_await lease->readSome(block.data() + staged, want)
                                        : co_await lease->readExact(block.data() + staged, want);
                                if (ec)
                                    throw boost::system::system_error(
                                        ec == asio::error::eof ? wire::error::end_of_stream : ec);
                                if (!n)
                                    throw std::runtime_error("Empty archive read");
                                const auto step = decoder.consume(view.substr(staged, n));
                                if (step.error_)
                                    throw boost::system::system_error(step.error_);
                                if (step.consumed_ != n)
                                    throw std::runtime_error("Archive decoder stalled");
                                staged += n;
                                if (staged == block.size() || limited)
                                {
                                    co_await x.write(x.received(), view.substr(0U, staged));
                                    staged = 0;
                                }
                            }
                            else
                            {
                                auto [ec, n] =
                                    co_await lease->readSome(hdr_buf.data(), hdr_buf.size());
                                if (ec)
                                    throw boost::system::system_error(
                                        ec == asio::error::eof ? wire::error::end_of_stream : ec);
                                if (!n)
                                    throw std::runtime_error("Empty archive read");
                                hdr_pos = 0;
                                hdr_end = n;
                            }
                        }
                        if (staged > 0U)
                            co_await x.write(x.received(), view.substr(0U, staged));
                        const bool clean =
                            lease->restore() && hdr_pos == hdr_end && input.size() == 0U;
                        lease.reset();
                        if (clean && parser.get().keep_alive() && !x.stop().stop_requested())
                        {
                            core::http::ConnectionPool::put(ex, pool_key,
                                                            connection.releaseStream());
                        }
                    }
                    else
                    {
                        input.reserve(64U * 1024U);
                        auto& body = parser.get().body();
                        while (!parser.is_done())
                        {
                            body.data = block.data();
                            body.size = block.size();
                            auto [error, used] = co_await wire::async_read(
                                socket, input, parser, asio::as_tuple(cobalt::use_op));
                            if (error && error != wire::error::need_buffer)
                                throw boost::system::system_error(error);
                            const auto count = block.size() - body.size;
                            if (count)
                                co_await x.write(x.received(),
                                                 std::string_view(block.data(), count));
                            else if (!parser.is_done())
                                throw std::runtime_error("Empty archive read");
                        }
                        if (parser.is_done() && parser.get().keep_alive() && !input.size() &&
                            !x.stop().stop_requested())
                        {
                            core::http::ConnectionPool::put(ex, pool_key,
                                                            connection.releaseStream());
                        }
                    }
                }
        };

        struct DirectSource
        {
                const std::string& url_;
                const TransferProxy& direct;
                const tx::TransferFlow& flow_;
                utils::ssl::ClientTLS tls_;
                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<void>
                {
                    auto consume = [&](core::http::StreamSource source) -> cobalt::task<void>
                    {
                        std::array<char, 64 * 1024> bytes;
                        while (auto n = co_await source(bytes))
                        {
                            if (flow_.limited())
                                co_await flow_.consume(n, receiver.stop());
                            if (!co_await receiver.append(receiver.received(),
                                                          std::span(bytes).first(n)))
                                throw std::runtime_error("Extraction stopped");
                        }
                    };

                    co_await fetchArchive(url_, tls_, direct, receiver.stop(), consume);
                }
        };
    } // namespace

    auto extractUrl(const client::ClientOptions& options, core::work::WorkManager& workers,
                    const client::DownloadRequest& request)
        -> cobalt::task<client::ExtractionResult>
    {
        DirectSource source{request.source_, options.outbound_, options.flow_,
                            utils::ssl::ClientTLS(true, options.trust_)};
        co_return co_await tx::extractDownload(
            options, workers, request, {}, pro::make_proxy_view<tx::ArchiveDownloadSource>(source));
    }

    auto readTaskArchive(tx::ArchiveTransfer& x, const std::string& token, tx::TaskSession& session)
        -> cobalt::task<void>
    {
        ArchivePeer peer{token, utils::ssl::ClientTLS(true, x.options_.trust_), &session};
        co_await peer.receive(x);
    }

    auto extractArchive(tx::ArchiveTransfer& x, const std::string& token)
        -> cobalt::task<client::ExtractionResult>
    {
        ArchivePeer peer{token, utils::ssl::ClientTLS(true, x.options_.trust_)};
        co_return co_await tx::runExtraction(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }

    auto downloadArchive(tx::ArchiveTransfer& x, const std::string& token)
        -> cobalt::task<client::DownloadResult>
    {
        ArchivePeer peer{token, utils::ssl::ClientTLS(true, x.options_.trust_)};
        co_return co_await tx::runArchive(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }
} // namespace netdisk::service::http
