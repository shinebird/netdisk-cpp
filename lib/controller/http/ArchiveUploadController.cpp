#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/UploadParser.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/detail/ChunkedDecoder.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/utils/ssl/DirectTlsLease.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        namespace tx = service::transfer;
        namespace http = boost::beast::http;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        using Status = http::status;
        using Field = http::field;
        // parser.put receives one contiguous flat_buffer. Its payload is borrowed until consume().
        struct BorrowedBody
        {
                using value_type = boost::asio::const_buffer;
                class Reader
                {
                        value_type& payload_;

                    public:
                        template <bool Request, class Fields>
                        Reader(http::header<Request, Fields>& /*header*/, value_type& payload)
                            : payload_(payload)
                        {
                        }
                        static void init(const boost::optional<std::uint64_t>& /*length*/,
                                         boost::beast::error_code& error)
                        {
                            error.clear();
                        }
                        auto put(boost::asio::const_buffer buffer, boost::beast::error_code& error)
                            -> std::size_t
                        {
                            error.clear();
                            payload_ = buffer;
                            return payload_.size();
                        }
                        static void finish(boost::beast::error_code& error) { error.clear(); }
                };
                using reader = Reader;
        };
        using Parser = http::request_parser<BorrowedBody>;
        struct Reply
        {
                Status status_;
                std::string body_;
        };
        void require(bool ok)
        {
            if (!ok)
                throw tx::UploadError(tx::Issue::invalid, "Invalid archive request");
        }
        auto fields(const Parser& body, tx::TransferTaskService* tasks, std::int64_t owner)
            -> tx::ArchiveUploadHeader
        {
            return detail::parseArchiveUploadHeader(body.get(), body.chunked(), tasks, owner,
                                                    /*http3=*/false);
        }

        auto extractContentDigest(std::string_view raw) -> std::string_view
        {
            std::string_view digest;
            std::size_t count = 0;
            while (!raw.empty())
            {
                const auto crlf = raw.find("\r\n");
                require(crlf != std::string_view::npos);
                const auto line = raw.substr(0U, crlf);
                raw.remove_prefix(crlf + 2U);
                if (line.empty())
                    break;
                const auto colon = line.find(':');
                require(colon != std::string_view::npos && colon > 0U);
                if (utils::string::iequalsAscii(line.substr(0U, colon), "Content-Digest"))
                {
                    digest = utils::string::trimAsciiOws(line.substr(colon + 1U));
                    ++count;
                }
            }
            require(count == 1U);
            return digest;
        }

        struct Source
        {
                core::http::SSLSocketType& stream_;
                boost::beast::flat_buffer& buffer_;
                Parser& body_;
                tx::TransferFlow flow_;
                std::stop_token stop_;
                bool& body_done_;
                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    if (body_.get().count(Field::expect))
                    {
                        http::response<http::empty_body> interim{Status::continue_, 11};
                        co_await http::async_write(stream_, interim, cobalt::use_op);
                    }
                    constexpr std::size_t kCap = 256UZ * 1024;
                    using Lease =
                        utils::ssl::DirectTlsLease<core::http::SSLSocketType::next_layer_type>;
                    body_.eager(false);
                    auto lease = Lease::tryAcquire(stream_, kCap, 17UZ * 1024);
                    const bool upgraded =
                        !lease && utils::ssl::swapTlsBuffers(stream_, 64UZ * 1024, 0);
                    boost::scope::scope_exit restore_tls(
                        [&]
                        {
                            if (lease && !lease->restore())
                                body_.get().keep_alive(false);
                            else if (upgraded && body_.get().keep_alive())
                                (void)utils::ssl::swapTlsBuffers(stream_, 0, 0);
                        });
                    std::vector<char> block(kCap);
                    if (lease)
                    {
                        core::http::detail::ChunkedDecoder decoder;
                        const std::string_view block_view(block.data(), block.size());
                        std::array<char, 256> hdr_buf{};
                        const std::string_view hdr_view(hdr_buf.data(), hdr_buf.size());
                        std::string raw_trailers;
                        std::size_t hdr_pos = 0;
                        std::size_t hdr_end = 0;
                        std::size_t staged = 0;
                        const bool limited = flow_.limited();
                        auto flush_staged = [&]() -> cobalt::task<bool>
                        {
                            if (staged == 0U)
                                co_return true;
                            if (flow_.limited())
                                co_await flow_.consume(staged, stop_);
                            const auto ok = co_await receiver.append(
                                receiver.received(), std::span(block).first(staged));
                            staged = 0U;
                            co_return ok;
                        };
                        auto append_staged = [&](std::string_view data) -> cobalt::task<bool>
                        {
                            while (!data.empty())
                            {
                                const auto take = std::min(data.size(), kCap - staged);
                                std::memcpy(block.data() + staged, data.data(), take);
                                staged += take;
                                data.remove_prefix(take);
                                if ((staged == kCap || limited) && !co_await flush_staged())
                                    co_return false;
                            }
                            co_return true;
                        };
                        while (buffer_.size() > 0U && !decoder.isDone())
                        {
                            const auto buf = buffer_.data();
                            const std::string_view extra(static_cast<const char*>(buf.data()),
                                                         buf.size());
                            const auto step = decoder.consume(extra);
                            if (step.error_)
                                throw boost::system::system_error(step.error_);
                            if (!step.trailer_.empty())
                                raw_trailers.append(step.trailer_);
                            if (!step.payload_.empty() && !co_await append_staged(step.payload_))
                            {
                                body_.get().keep_alive(false);
                                co_return std::string{};
                            }
                            buffer_.consume(step.consumed_);
                            if (!step.consumed_ && !decoder.isDone())
                                throw std::runtime_error("Archive decoder stalled");
                        }
                        while (!decoder.isDone())
                        {
                            if (stop_.stop_requested())
                                throw std::runtime_error("Archive stopped");
                            if (hdr_pos < hdr_end)
                            {
                                const auto step =
                                    decoder.consume(hdr_view.substr(hdr_pos, hdr_end - hdr_pos));
                                hdr_pos += step.consumed_;
                                if (step.error_)
                                    throw boost::system::system_error(step.error_);
                                if (!step.trailer_.empty())
                                    raw_trailers.append(step.trailer_);
                                if (!step.payload_.empty())
                                {
                                    if (!co_await append_staged(step.payload_))
                                    {
                                        body_.get().keep_alive(false);
                                        co_return std::string{};
                                    }
                                }
                                else if (!step.consumed_ && !decoder.isDone())
                                {
                                    throw std::runtime_error("Archive decoder stalled");
                                }
                            }
                            else if (decoder.inBody())
                            {
                                const auto space = kCap - staged;
                                const auto want = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(space, decoder.remaining()));
                                auto [ec, n] =
                                    limited
                                        ? co_await lease->readSome(block.data() + staged, want)
                                        : co_await lease->readExact(block.data() + staged, want);
                                if (ec)
                                    throw boost::system::system_error(
                                        ec == boost::asio::error::eof ? http::error::end_of_stream
                                                                      : ec);
                                if (!n)
                                    throw std::runtime_error("Empty archive read");
                                const auto step = decoder.consume(block_view.substr(staged, n));
                                if (step.error_)
                                    throw boost::system::system_error(step.error_);
                                if (step.consumed_ != n)
                                    throw std::runtime_error("Archive decoder stalled");
                                staged += n;
                                if ((staged == kCap || limited) && !co_await flush_staged())
                                {
                                    body_.get().keep_alive(false);
                                    co_return std::string{};
                                }
                            }
                            else
                            {
                                auto [ec, n] =
                                    co_await lease->readSome(hdr_buf.data(), hdr_buf.size());
                                if (ec)
                                    throw boost::system::system_error(
                                        ec == boost::asio::error::eof ? http::error::end_of_stream
                                                                      : ec);
                                if (!n)
                                    throw std::runtime_error("Empty archive read");
                                hdr_pos = 0;
                                hdr_end = n;
                            }
                        }
                        if (!co_await flush_staged())
                        {
                            body_.get().keep_alive(false);
                            co_return std::string{};
                        }
                        const bool clean =
                            lease->restore() && hdr_pos == hdr_end && buffer_.size() == 0U;
                        lease.reset();
                        body_done_ = clean;
                        if (!clean)
                            body_.get().keep_alive(false);
                        co_return service::http::parseDigest(extractContentDigest(raw_trailers));
                    }
                    buffer_.reserve(64U * 1024U);
                    std::size_t filled = 0;
                    auto flush_block = [&]() -> cobalt::task<bool>
                    {
                        if (filled == 0)
                            co_return true;
                        const auto ok = co_await receiver.append(receiver.received(),
                                                                 std::span(block).first(filled));
                        filled = 0;
                        co_return ok;
                    };
                    auto push_payload = [&](std::span<const char> data) -> cobalt::task<bool>
                    {
                        if (flow_.limited())
                            co_await flow_.consume(data.size(), stop_);
                        while (!data.empty())
                        {
                            const auto take = std::min(data.size(), kCap - filled);
                            std::memcpy(block.data() + filled, data.data(), take);
                            filled += take;
                            data = data.subspan(take);
                            if (filled == kCap && !co_await flush_block())
                                co_return false;
                        }
                        co_return true;
                    };
                    constexpr std::size_t read_limit = 64U * 1024U;
                    bool need_more = buffer_.size() == 0;
                    while (!body_.is_done())
                    {
                        if (stop_.stop_requested())
                            throw std::runtime_error("Archive stopped");
                        if (need_more)
                        {
                            if (buffer_.size() >= read_limit)
                                throw boost::system::system_error(http::error::header_limit);
                            auto mb = buffer_.prepare(read_limit - buffer_.size());
                            const auto n = co_await stream_.async_read_some(mb, cobalt::use_op);
                            buffer_.commit(n);
                        }
                        boost::beast::error_code error;
                        const auto used = body_.put(buffer_.data(), error);
                        if (error && error != http::error::need_more)
                            throw boost::system::system_error(error);
                        const auto payload = std::exchange(body_.get().body(), {});
                        if (payload.size() != 0)
                        {
                            if (!co_await push_payload(std::span(
                                    static_cast<const char*>(payload.data()), payload.size())))
                                co_return std::string{};
                        }
                        buffer_.consume(used);
                        need_more = buffer_.size() == 0 || error == http::error::need_more;
                    }
                    if (!co_await flush_block())
                        co_return std::string{};
                    body_done_ = body_.is_done();
                    require(body_done_ && body_.get().count(Field::content_digest) == 1);
                    co_return service::http::parseDigest(body_.get()[Field::content_digest]);
                }
        };
        auto describe(const tx::ArchiveReceipt& r) -> json::object
        {
            json::object doc{
                {         "state",                       "COMMITTED"},
                {   "archiveSize",   std::to_string(r.archive_size_)},
                { "extractedSize", std::to_string(r.extracted_size_)},
                {     "fileCount",          std::to_string(r.files_)},
                {"directoryCount",    std::to_string(r.directories_)},
                {        "sha256",                tx::hex(r.digest_)}
            };
            service::http::linkwire::describe(doc, r.links_);
            service::http::skipwire::describe(doc, r.skipped_);
            if (r.incremental_)
                doc["incremental"] = service::http::encodeIncremental(*r.incremental_);
            return doc;
        }
        auto describe(const tx::ArchiveStatus& status) -> json::object
        {
            auto out = status.receipt_ ? describe(*status.receipt_) : json::object{};
            out["receiptId"] = tx::hex(status.id_);
            out["state"] = tx::receiptName(status.state_);
            out["createdAtMs"] = status.created_;
            if (status.finished_)
                out["finishedAtMs"] = status.finished_;
            if (status.published_)
                out["publishedFiles"] = std::to_string(status.published_);
            if (auto code = status.failure_.empty() ? tx::receiptError(status.state_)
                                                    : std::string_view(status.failure_);
                !code.empty())
                out["errorCode"] = code;
            return out;
        }
        auto failure() -> Reply
        {
            auto error = [](Status status, std::string_view message)
            {
                return Reply{
                    status, json::serialize(json::object{{"error", message}}
                     )
                };
            };
            try
            {
                throw;
            }
            catch (const tx::PartialPublication& e)
            {
                return {
                    Status::internal_server_error,
                    json::serialize(json::object{{"state", "PARTIAL"},
                                                 {"published", std::to_string(e.published_)}}
                    )
                };
            }
            catch (const tx::UploadError& e)
            {
                using enum tx::Issue;
                switch (e.issue_)
                {
                case missing:
                    return error(Status::not_found, e.what());
                case invalid:
                    return error(Status::bad_request, e.what());
                case exists:
                case conflict:
                    return error(Status::conflict, e.what());
                case denied:
                    return error(Status::forbidden, e.what());
                case limit:
                    return error(Status::payload_too_large, e.what());
                case digest:
                    return error(Status::unprocessable_entity, e.what());
                default:
                    break;
                }
            }
            catch (const std::invalid_argument&)
            {
                return error(Status::bad_request, "Invalid archive request");
            }
            catch (const core::work::WorkException&)
            {
                return error(Status::service_unavailable, "Archive worker unavailable");
            }
            catch (const boost::system::system_error&)
            {
                return error(Status::bad_request, "Incomplete archive request");
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::no_space_on_device)
                    return error(Status::insufficient_storage, "Insufficient storage");
                if (e.code() == std::errc::permission_denied ||
                    e.code() == std::errc::operation_not_permitted)
                    return error(Status::forbidden, "Permission denied");
            }
            catch (...)
            {
            }
            return error(Status::internal_server_error, "Archive upload failed");
        }
    } // namespace
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(uploadArchive)
        {
            auto flow =
                service::http::bodyFlow(config.workers(), std::any_cast<std::int64_t>(extra_data),
                                        service::transfer::Direction::receive);
            Parser body{std::move(parser)};
            bool body_done = false;
            try
            {
                auto header = fields(body, config.tasks_, std::any_cast<std::int64_t>(extra_data));
                if (header.links_ != utils::compression::ArchiveLinks::off &&
                    (!config.tasks_ || !config.tasks_->allow_archive_links_))
                    throw tx::UploadError(tx::Issue::denied, "Link restoration disabled");
                header.owner_ = std::any_cast<std::int64_t>(extra_data);
                if (config.tasks_)
                    header.receipts_ = &config.tasks_->receipts_;
                Source source{stream, buffer, body, flow, config.workers().stopToken(), body_done};
                const auto result = co_await tx::receiveArchive(
                    config.workers(), header, pro::make_proxy_view<tx::ArchiveUploadSource>(source),
                    config.workers().stopToken());
                auto doc = describe(result);
                if (header.receipt_id_)
                    doc["receiptId"] = tx::hex(*header.receipt_id_);
                extra_data = Reply{Status::ok, json::serialize(doc)};
            }
            catch (...)
            {
                extra_data = failure();
                if (!body_done)
                    body.get().keep_alive(false);
            }
            body.get().body() = {};
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(archiveReceipt)
        {
            Reply reply;
            try
            {
                auto* obj = std::any_cast<const json::value&>(extra_data).if_object();
                require(config.tasks_ && obj && obj->size() == 1 &&
                        !connection.getRequestProxy()->target().contains('?'));
                auto* field = obj->if_contains("receiptId");
                require(field && field->is_string());
                auto id = tx::binary(field->as_string(), 16);
                auto result = co_await config.tasks_->receipts_.query(
                    config.workers(), connection.user_id_, std::move(id),
                    config.workers().stopToken());
                reply = {Status::ok, json::serialize(describe(result))};
            }
            catch (...)
            {
                reply = failure();
            }
            http::fields headers;
            headers.set(Field::cache_control, "private, no-store");
            co_await connection.staticBodyReply(reply.status_, reply.body_, reply.body_.size(),
                                                "application/json", config, headers);
        }
        NETDISK_CONTROLLER_RESPONSE(uploadArchive)
        {
            const auto& reply = std::any_cast<const Reply&>(extra_data);
            co_await connection.staticBodyReply(reply.status_, reply.body_, reply.body_.size(),
                                                "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
