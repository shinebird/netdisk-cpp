#include "ArchiveUploadClient.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <charconv>
#include <exception>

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
        namespace detail = core::http::detail;
        namespace wire = boost::beast::http;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        namespace asio = boost::asio;
        using Response = wire::response<wire::string_body>;
        auto number(const json::value& field) -> std::uint64_t
        {
            const auto& text = field.as_string();
            std::uint64_t value{};
            auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{} || end != text.data() + text.size())
                throw std::runtime_error("Invalid archive receipt");
            return value;
        }
        [[noreturn]] void reject(const Response& response, tx::TaskSession* task)
        {
            boost::system::error_code ec;
            auto doc = json::parse(response.body(), ec);
            if (!ec && doc.is_object() && doc.as_object().contains("state") &&
                doc.at("state") == "PARTIAL")
            {
                const auto count = number(doc.at("published"));
                if (task && task->sending_end_ && response.result_int() == 500 && count &&
                    count <= task->completed_.load())
                    task->published_ = count;
                throw std::runtime_error("Partial archive publication: " + std::to_string(count));
            }
            // A server error after the final chunk gives no evidence of rollback.
            if (task && response.result_int() >= 400 && response.result_int() < 500)
                task->rejected_ = true;
            if (!ec && doc.is_object())
            {
                if (auto* p = doc.as_object().if_contains("error");
                    p && p->is_string() &&
                    utils::compression::comparisonError(std::string_view(p->as_string())))
                    throw std::runtime_error(std::string(p->as_string()));
            }
            throw std::runtime_error("Archive upload HTTP " +
                                     std::to_string(response.result_int()));
        }
        auto receipt(const Response& response, const tx::ArchiveUploadTransfer& x)
            -> tx::ArchiveReceipt
        {
            auto doc = json::parse(response.body());
            if (doc.at("state") != "COMMITTED" ||
                (x.check_ &&
                 std::string_view(doc.at("receiptId").as_string()) != tx::hex(x.check_->id_)))
                throw std::runtime_error("Archive upload not confirmed");
            return {number(doc.at("archiveSize")),
                    number(doc.at("extractedSize")),
                    number(doc.at("fileCount")),
                    number(doc.at("directoryCount")),
                    tx::binary(std::string_view(doc.at("sha256").as_string()), 32),
                    linkwire::stats(doc),
                    skipwire::stats(doc),
                    false,
                    {},
                    doc.as_object().contains("incremental")
                        ? std::optional(decodeIncremental(doc.at("incremental").as_object()))
                        : std::nullopt};
        }
        struct ArchivePeer
        {
                const std::string& token_;
                utils::ssl::ClientTLS tls_;
                auto send(tx::ArchiveUploadTransfer& x) -> cobalt::task<tx::ArchiveReceipt>
                {
                    co_await checkArchivePeer(x, token_);
                    const auto executor = co_await cobalt::this_coro::executor;
                    auto url = boost::urls::parse_uri(x.options_.server_).value();
                    const auto& profile = *x.plan_.profile_;
                    const bool tar = profile.method_ == "tar";
                    using Block = utils::compression::TarBlockSize;
                    auto block = tar ? Block::large : Block::regular;
                    auto capacity = static_cast<std::size_t>(block);
                    TransferConnection peer(executor, tls_, url.authority(), x.options_.stop_,
                                            tar ? capacity + detail::tls_output_overhead : 0);
                    co_await peer.connect(true, x.options_.outbound_);
                    auto& stream = peer.stream();
                    wire::request<wire::empty_body> request(wire::verb::post,
                                                            "/service/file/upload/archive", 11);
                    request.set(wire::field::host, url.encoded_authority());
                    request.set("username", x.options_.username_);
                    request.set("Token", token_);
                    request.set(wire::field::content_type, "application/octet-stream");
                    if (x.plan_.links_)
                    {
                        request.set("Netdisk-Archive-Links", "1");
                        request.set("Netdisk-Archive-Link-Fallback",
                                    x.request_.links_ == utils::compression::ArchiveLinks::copy
                                        ? "copy"
                                        : "error");
                    }
                    if (x.request_.plan_)
                        request.set("Netdisk-Archive-Incremental",
                                    boost::json::serialize(encodeTicket(x.request_.plan_->key_)));
                    else
                        request.set(
                            x.request_.conflict_ ==
                                    utils::compression::ArchiveConflictPolicy::skip_identical
                                ? "Netdisk-Archive-Skip-Identical-Directory"
                            : x.request_.conflict_ == utils::compression::ArchiveConflictPolicy::
                                                          overwrite_if_different
                                ? "Netdisk-Archive-Overwrite-If-Different-Directory"
                            : x.request_.conflict_ ==
                                    utils::compression::ArchiveConflictPolicy::skip
                                ? "Netdisk-Archive-Skip-Existing-Directory"
                            : x.plan_.links_ ? "Netdisk-Archive-Linked-Directory"
                                             : "Netdisk-Archive-Directory",
                            utils::url::encodeBase64(x.request_.directory_).value());
                    request.set("Netdisk-Archive-Method", profile.method_);
                    if (!profile.codec_.empty())
                        request.set("Netdisk-Archive-Codec", profile.codec_);
                    request.set("Netdisk-Archive-Level", std::to_string(x.plan_.level_));
                    request.set("Netdisk-Archive-Confirmed",
                                x.request_.conflict_ ==
                                        utils::compression::ArchiveConflictPolicy::overwrite
                                    ? "true"
                                    : "false");
                    if (x.check_)
                        request.set("Netdisk-Archive-Receipt-Id", tx::hex(x.check_->id_));
                    request.set(wire::field::expect, "100-continue");
                    request.set(wire::field::trailer, "Content-Digest");
                    request.chunked(true);
                    request.keep_alive(false);
                    wire::request_serializer<wire::empty_body> serializer(request);
                    co_await wire::async_write_header(stream, serializer, cobalt::use_op);
                    boost::beast::flat_buffer input;
                    wire::response_parser<wire::string_body> interim;
                    interim.body_limit(65536);
                    co_await wire::async_read(stream, input, interim, cobalt::use_op);
                    if (interim.get().result() != wire::status::continue_)
                        reject(interim.get(), x.task_.get());
                    x.start(executor, block);
                    bool terminating = false;
                    tx::ArchiveReceipt result;
                    auto transmit = [&]() -> cobalt::task<void>
                    {
                        detail::ChunkBuffer buffer(capacity);
                        while (const auto n = co_await x.read(buffer.payload()))
                        {
                            co_await writeArchiveFrame(stream, buffer, n);
                            x.advance(n);
                        }
                        wire::fields trailers;
                        trailers.set(wire::field::content_digest, contentDigest(x.digest()));
                        const auto end = wire::make_chunk_last(trailers);
                        co_await x.prepareCommit();
                        if (x.options_.stop_.stop_requested())
                            throw std::runtime_error("Archive stopped");
                        terminating = true;
                        if (x.task_)
                        {
                            // The final file count is known only at EOF. From here we await the
                            // receipt.
                            x.task_->count_ = x.task_->completed_.load();
                            x.task_->sending_end_ = true;
                        }
                        co_await asio::async_write(stream, end, cobalt::use_op);
                    };
                    bool response_complete = false;
                    auto receive = [&]() -> cobalt::task<void>
                    {
                        wire::response_parser<wire::string_body> parser;
                        parser.body_limit(65536);
                        co_await wire::async_read(stream, input, parser, cobalt::use_op);
                        response_complete = true;
                        if (parser.get().result_int() != 200)
                            reject(parser.get(), x.task_.get());
                        if (!terminating)
                            throw std::runtime_error("Premature archive response");
                        result = receipt(parser.get(), x);
                    };
                    std::exception_ptr failure;
                    auto guard = [&](cobalt::task<void> op) -> cobalt::task<void>
                    {
                        try
                        {
                            co_await std::move(op);
                        }
                        catch (...)
                        {
                            if (!failure)
                                failure = std::current_exception();
                            x.cancel();
                            boost::system::error_code ignored;
                            stream.next_layer().cancel(ignored);
                            stream.next_layer().shutdown(asio::ip::tcp::socket::shutdown_both,
                                                         ignored);
                        }
                    };
                    co_await cobalt::join(guard(transmit()), guard(receive()));
                    if (failure)
                    {
                        bool lost = false;
                        try
                        {
                            std::rethrow_exception(failure);
                        }
                        catch (const boost::system::system_error&)
                        {
                            lost = true;
                        }
                        catch (...)
                        {
                        }
                        if (lost && !response_complete)
                            if (auto restored = co_await x.recover(token_, terminating))
                                co_return *restored;
                        std::rethrow_exception(failure);
                    }
                    co_return result;
                }
        };
    } // namespace
    auto sendTaskArchive(const client::ClientOptions& options,
                         const client::ArchiveUploadRequest& request, const std::string& token,
                         const core::work::WorkPermit& permit,
                         std::shared_ptr<transfer::TaskSession> task) -> boost::cobalt::task<void>
    {
        ArchivePeer peer{token, utils::ssl::ClientTLS(true, options.trust_)};
        co_await tx::executeArchiveUpload(options, request, permit,
                                          pro::make_proxy_view<tx::ArchiveUploadTransport>(peer),
                                          std::move(task));
    }
    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token)
        -> cobalt::task<client::ArchiveUploadResult>
    {
        ArchivePeer peer{token, utils::ssl::ClientTLS(true, options.trust_)};
        co_return co_await tx::runArchiveUpload(
            options, workers, request, pro::make_proxy_view<tx::ArchiveUploadTransport>(peer));
    }
} // namespace netdisk::service::http
