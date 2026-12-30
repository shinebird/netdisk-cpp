#include "netdisk-cpp/service/http3/UploadClient.hpp"
#include "UploadSession.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadStream.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTask.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http3/DownloadClient.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/error.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    namespace
    {
        namespace tx = service::transfer;
        namespace asio = boost::asio;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        using tx::Operation;
        using tx::Reply;
        using tx::Transfer;

        auto jsonText(const json::value& value) -> std::string
        {
            return std::string(value.as_string());
        }

        auto jsonNumber(const json::value& value) -> std::uint64_t
        {
            const auto& s = value.as_string();
            const auto parsed = utils::string::parseUint64({s.data(), s.size()});
            if (!parsed)
                throw std::runtime_error("Invalid upload length");
            return *parsed;
        }

        void decodeDelta(const json::value& doc, Reply& r)
        {
            if (auto d = doc.try_at("delta"))
            {
                if (d->at("version") != 1)
                    throw std::runtime_error("Invalid delta version");
                r.delta_.enabled_ = true;
                r.delta_.fallback_ = d->at("fallback").as_bool();
                r.delta_.reused_ = jsonNumber(d->at("reusedBytes"));
                r.delta_.literal_ = jsonNumber(d->at("literalBytes"));
                r.delta_.signatures_ = jsonNumber(d->at("signatureBytes"));
                auto digest = jsonText(d->at("sourceSha256"));
                if (!digest.empty())
                    r.delta_.digest_ = tx::binary(digest, 32);
            }
        }

        auto deltaBody(const Transfer& x) -> std::string
        {
            std::string data;
            auto add = [&](std::uint64_t n)
            {
                for (int shift = 56; shift >= 0; shift -= 8)
                    data.push_back(static_cast<char>(n >> shift));
            };
            for (const auto& op : x.slices_)
            {
                add(op.copy_ ? op.source_offset_ : UINT64_MAX);
                add(op.length_);
                if (!op.copy_)
                    data.append(x.source_->data().substr(op.output_offset_ - x.source_->offset(),
                                                         op.length_));
            }
            return data;
        }

        auto decodeReceipt(const json::value& doc) -> Reply
        {
            Reply r;
            r.state_ = "COMMITTED";
            decodeDelta(doc, r);
            r.id_ = tx::binary(jsonText(doc.at("uploadId")), 16);
            r.size_ = r.offset_ = jsonNumber(doc.at("bytesWritten"));
            r.digest_ = tx::binary(jsonText(doc.at("sha256")), 32);
            r.committed_ = doc.at("committedAtMs").as_int64();
            return r;
        }

        auto decodeReply(Operation op, const json::value& doc) -> Reply
        {
            Reply r;
            if (op == Operation::capabilities)
            {
                if (doc.at("version") != 1)
                    throw std::runtime_error("Unsupported server version");
                r.ordinary_ = true;
                if (auto d = doc.try_at("fileDelta"))
                    r.supports_delta_ = d->at("version") == 1 && d->at("upload") == true &&
                                        d->at("weakAlgorithm") == "rollsum32" &&
                                        d->at("strongAlgorithm") == "sha256";
                if (auto caps = doc.try_at("resumableUpload"))
                {
                    r.checkpoint_ = caps->at("checkpointBytes").to_number<unsigned>();
                    r.chunk_ = caps->at("maxChunkBytes").to_number<unsigned>();
                    r.cross_ = caps->at("crossProtocol").as_bool();
                    if (auto pd = caps->try_at("prefixDigest"); pd && pd->is_bool())
                        r.prefix_digest_ = pd->as_bool();
                    if (auto su = caps->try_at("streamUpload"); su && su->is_bool())
                        r.stream_upload_ = su->as_bool();
                    if (!r.checkpoint_ || !r.chunk_)
                        throw std::runtime_error("Invalid upload capabilities");
                }
                return r;
            }
            if (op == Operation::commit)
                return decodeReceipt(doc);
            r.state_ = jsonText(doc.at("state"));
            decodeDelta(doc, r);
            r.id_ = tx::binary(jsonText(doc.at("uploadId")), 16);
            r.directory_ = jsonText(doc.at("directory"));
            r.name_ = jsonText(doc.at("fileName"));
            r.size_ = jsonNumber(doc.at("fileSize"));
            r.offset_ = jsonNumber(doc.at("committedOffset"));
            r.verified_ = jsonNumber(doc.at("verifiedBytes"));
            r.prefix_ = tx::binary(jsonText(doc.at("prefixSha256")), 32);
            if (auto p = doc.try_at("receipt"))
            {
                auto original = decodeReceipt(*p);
                if (original.id_ != r.id_ || original.size_ != r.size_)
                    throw std::runtime_error("Wrong receipt");
                r.committed_ = original.committed_;
                r.digest_ = std::move(original.digest_);
            }
            return r;
        }

        auto readAllBody(core::http3::ClientStreamHandle& stream, std::size_t limit,
                         std::stop_token stop) -> cobalt::task<std::string>
        {
            std::string body;
            std::array<std::byte, 64UZ * 1024UZ> buf{};
            while (true)
            {
                const std::size_t got = co_await stream.asyncReadData(buf, stop);
                if (got == 0UZ)
                    break;
                if (body.size() + got > limit)
                    throw std::runtime_error("HTTP/3 response body too large");
                body.append(reinterpret_cast<const char*>(buf.data()), got);
            }
            co_return body;
        }

        void mapUploadStatus(unsigned code, std::string_view body, Operation op)
        {
            if (code == 401U)
                throw std::runtime_error("Login expired; sign in again");
            if (code >= 500U || code == 408U)
                throw tx::Retryable("HTTP/3 server unavailable");
            if (code == 400U)
                throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
            if (code == 403U)
                throw tx::UploadError(tx::Issue::denied, "Upload denied");
            if (code == 429U)
                throw tx::UploadError(tx::Issue::limit, "Upload limit exceeded");
            if (code == 409U)
            {
                boost::system::error_code ec;
                auto detail = json::parse(body, ec);
                if (!ec && detail.try_at("error") && detail.at("error") == "Upload busy")
                    throw tx::Retryable("Upload busy");
                if (!ec && detail.try_at("error") && detail.at("error") == "File already exists")
                    throw tx::UploadError(tx::Issue::exists, "File already exists");
            }
            if (code != 200U && !(code == 404U && op == Operation::capabilities))
                throw std::runtime_error("Upload HTTP/3 " + std::to_string(code));
        }

        auto decodeArchiveStatus(const json::value& doc, const std::string& id) -> tx::ArchiveStatus
        {
            tx::ArchiveStatus out;
            out.id_ = tx::binary(doc.at("receiptId").as_string(), 16);
            out.created_ = doc.at("createdAtMs").to_number<std::int64_t>();
            if (auto* p = doc.as_object().if_contains("finishedAtMs"))
                out.finished_ = p->to_number<std::int64_t>();
            const auto& state = doc.at("state").as_string();
            using enum tx::ReceiptState;
            if (state == "RECEIVING")
                out.state_ = receiving;
            else if (state == "PUBLISHING")
                out.state_ = publishing;
            else if (state == "FAILED")
                out.state_ = failed;
            else if (state == "IN_DOUBT")
                out.state_ = in_doubt;
            else if (state == "PARTIAL")
                out.state_ = partial;
            else if (state == "COMMITTED")
                out.state_ = committed;
            else
                throw std::runtime_error("Unknown receipt state");
            if (auto* p = doc.as_object().if_contains("publishedFiles"))
                out.published_ = jsonNumber(*p);
            const auto& fields = doc.as_object();
            auto error = tx::receiptError(out.state_);
            if (out.state_ == failed && fields.contains("errorCode") &&
                utils::compression::comparisonError(
                    std::string_view(fields.at("errorCode").as_string())))
            {
                out.failure_ = std::string_view(fields.at("errorCode").as_string());
                error = out.failure_;
            }
            if (fields.contains("errorCode") != !error.empty() ||
                (!error.empty() && std::string_view(fields.at("errorCode").as_string()) != error) ||
                fields.contains("publishedFiles") != (out.state_ == partial) ||
                fields.contains("finishedAtMs") != (out.finished_ > 0))
                throw std::runtime_error("Invalid archive receipt fields");
            if (out.state_ == committed || fields.contains("sha256") ||
                fields.contains("fileCount") || fields.contains("archiveSize") ||
                fields.contains("extractedSize") || fields.contains("directoryCount"))
            {
                out.receipt_ = tx::ArchiveReceipt{
                    jsonNumber(doc.at("archiveSize")),
                    jsonNumber(doc.at("extractedSize")),
                    jsonNumber(doc.at("fileCount")),
                    jsonNumber(doc.at("directoryCount")),
                    tx::binary(doc.at("sha256").as_string(), 32),
                    service::http::linkwire::stats(doc),
                    service::http::skipwire::stats(doc),
                    false,
                    {},
                    fields.contains("incremental") ? std::optional(service::http::decodeIncremental(
                                                         doc.at("incremental").as_object()))
                                                   : std::nullopt};
            }
            tx::validateStatus(out, id);
            return out;
        }

        struct UploadPeer
        {
                const client::ClientOptions& options_;
                const std::string& token_;
                std::shared_ptr<UploadSession>& session_;
                std::uint16_t port_;
                Attempt& attempt_;
                std::string authority_;

                UploadPeer(const client::ClientOptions& options, const std::string& token,
                           std::shared_ptr<UploadSession>& session, std::uint16_t port,
                           Attempt& attempt)
                    : options_(options), token_(token), session_(session), port_(port),
                      attempt_(attempt),
                      authority_(
                          boost::urls::parse_uri(options.server_).value().encoded_authority())
                {
                }

                auto streamUpload(Transfer& x) -> cobalt::task<Reply>
                {
                    auto conn = co_await session_->ensureConnected(options_, port_);
                    const auto& t = x.task_;
                    const auto start_off = x.source_->offset();
                    std::vector<std::pair<std::string, std::string>> headers{
                        {     "username",       x.options_.username_},
                        {        "token",                     token_},
                        {    "upload-id",             tx::hex(t.id_)},
                        {"upload-offset",  std::to_string(start_off)},
                        {"upload-stream",                        "1"},
                        { "content-type", "application/octet-stream"},
                    };
                    attempt_.write_submitted_ = true;
                    auto stream = conn->openStreamingStream(
                        "POST", authority_, "/service/file/uploads/write", headers, false);
                    tx::StreamWindow win(x);
                    Reply last_reply;
                    std::exception_ptr rd_err;
                    std::exception_ptr wr_err;
                    bool rd_done = false;
                    const auto conn_ex = co_await cobalt::this_coro::executor;
                    asio::steady_timer wake(conn_ex);
                    wake.expires_at(asio::steady_timer::time_point::max());

                    auto reader = [&](asio::executor_arg_t,
                                      cobalt::executor) -> cobalt::promise<void>
                    {
                        try
                        {
                            const auto resp = co_await stream->asyncReadHeaders(options_.stop_);
                            if (resp.status_code_ != 200U)
                                throw std::runtime_error("Stream HTTP/3 " +
                                                         std::to_string(resp.status_code_));
                            std::string acc;
                            std::array<std::byte, 64UZ * 1024UZ> buf{};
                            while (true)
                            {
                                const std::size_t got =
                                    co_await stream->asyncReadData(buf, options_.stop_);
                                if (got == 0UZ)
                                    break;
                                acc.append(reinterpret_cast<const char*>(buf.data()), got);
                                while (true)
                                {
                                    const auto nl = acc.find('\n');
                                    if (nl == std::string::npos)
                                        break;
                                    const auto line = std::string_view(acc).substr(0, nl);
                                    if (!line.empty())
                                    {
                                        auto doc = json::parse(line);
                                        auto r = decodeReply(Operation::write, doc);
                                        win.acceptAck(r.offset_, r.prefix_);
                                        last_reply = std::move(r);
                                        wake.cancel();
                                    }
                                    acc.erase(0, nl + 1);
                                }
                            }
                        }
                        catch (...)
                        {
                            rd_err = std::current_exception();
                            wake.cancel();
                        }
                        rd_done = true;
                    };
                    auto rd = reader(asio::executor_arg, conn_ex);

                    auto put_u64 = [](std::byte* p, std::uint64_t v)
                    {
                        for (int i = 0; i < 8; ++i)
                            p[i] = static_cast<std::byte>((v >> (i * 8)) & 0xFF);
                    };

                    try
                    {
                        do
                        {
                            while (win.inflight() >= tx::StreamWindow::max_inflight && !rd_err &&
                                   !rd_done)
                            {
                                wake.expires_at(asio::steady_timer::time_point::max());
                                boost::system::error_code ec;
                                co_await wake.async_wait(asio::redirect_error(cobalt::use_op, ec));
                            }
                            if (rd_err)
                                std::rethrow_exception(rd_err);
                            const auto cur_off = win.curOffset();
                            const auto cur_data = win.curData();
                            const auto& cur_dig = win.curDigest();
                            win.pushCurrent();
                            win.beginPrefetch(conn_ex, options_.stop_);

                            std::array<std::byte, 48> hdr{};
                            put_u64(hdr.data(), cur_off);
                            put_u64(hdr.data() + 8, cur_data.size());
                            std::memcpy(hdr.data() + 16, cur_dig.data(), 32);
                            co_await stream->asyncWriteData(hdr, false, options_.stop_);

                            std::size_t sent = 0UZ;
                            while (sent < cur_data.size())
                            {
                                x.check();
                                std::size_t blk =
                                    std::min<std::size_t>(tx::chunk_bytes, cur_data.size() - sent);
                                std::optional<tx::RateGrant> grant;
                                if (options_.flow_.limited())
                                {
                                    grant.emplace(
                                        co_await options_.flow_.acquire(blk, options_.stop_));
                                    blk = grant->size();
                                }
                                if (grant)
                                    grant->commit(blk);
                                co_await stream->asyncWriteData(
                                    std::span(
                                        reinterpret_cast<const std::byte*>(cur_data.data() + sent),
                                        blk),
                                    false, options_.stop_);
                                sent += blk;
                            }
                        }
                        while (co_await win.advance(options_.stop_));
                        std::array<std::byte, 16> end_hdr{};
                        co_await stream->asyncWriteData(end_hdr, true, options_.stop_);
                    }
                    catch (...)
                    {
                        wr_err = std::current_exception();
                        stream->close();
                    }
                    co_await win.waitPrefetch();
                    co_await rd;
                    stream->close();
                    if (wr_err)
                        std::rethrow_exception(wr_err);
                    if (rd_err)
                        std::rethrow_exception(rd_err);
                    if (!win.empty())
                        throw tx::Retryable("Incomplete stream ACKs");
                    co_return last_reply;
                }

                auto exchange(Operation op, Transfer& x) -> cobalt::task<Reply>
                {
                    try
                    {
                        if (op == Operation::write && !x.task_.delta_ && x.prefix_digest_ &&
                            x.stream_upload_)
                            co_return co_await streamUpload(x);
                        co_return co_await request(op, x);
                    }
                    catch (const core::http3::Failure& failure)
                    {
                        if (options_.stop_.stop_requested() ||
                            (!failure.unavailable() &&
                             failure.kind() != core::http3::FailureKind::stream_reset &&
                             failure.kind() != core::http3::FailureKind::stream_rejected))
                            throw;
                        if (op == Operation::ordinary && attempt_.write_submitted_)
                            throw std::runtime_error(
                                "Upload result uncertain; check the destination before retrying");
                        if (op != Operation::capabilities && op != Operation::ordinary)
                            throw tx::Retryable("Interrupted HTTP/3 exchange");
                        throw;
                    }
                }

                auto request(Operation op, Transfer& x) -> cobalt::task<Reply>
                {

                    const auto& t = x.task_;
                    std::string method = op == Operation::capabilities ? "GET" : "POST";
                    std::string path;
                    std::vector<std::pair<std::string, std::string>> headers{
                        {"username", x.options_.username_},
                        {   "token",               token_},
                    };
                    std::string body;
                    bool streaming = false;

                    if (op == Operation::capabilities)
                        path = "/service/capabilities";
                    else if (op == Operation::ordinary)
                    {
                        path = "/service/file/upload";
                        headers.emplace_back(
                            "info", json::serialize(json::object{
                                        {     "path", utils::url::encodeBase64(t.directory_).value()},
                                        { "fileName",      utils::url::encodeBase64(t.name_).value()},
                                        {     "size",                                        t.size_},
                                        {"confirmed",                                   t.confirmed_}
                        }));
                        headers.emplace_back("content-length", std::to_string(t.size_));
                        streaming = true;
                    }
                    else if (op == Operation::write)
                    {
                        std::string_view part = x.source_->data();
                        path = "/service/file/uploads/write";
                        headers.emplace_back("content-type", "application/octet-stream");
                        headers.emplace_back("upload-id", tx::hex(t.id_));
                        headers.emplace_back("upload-offset", std::to_string(x.source_->offset()));
                        headers.emplace_back("upload-part-length", std::to_string(part.size()));
                        headers.emplace_back(x.prefix_digest_ ? "upload-prefix-sha256"
                                                              : "upload-part-sha256",
                                             tx::hex(x.source_->part()));
                        if (t.delta_)
                        {
                            path = "/service/file/uploads/delta/write";
                            headers.emplace_back("upload-delta-mode",
                                                 x.cursor_ ? "copy" : "literal");
                            if (x.cursor_)
                                headers.emplace_back("upload-source-sha256",
                                                     tx::hex(x.plan_->digest_));
                            body = deltaBody(x);
                        }
                        else
                        {
                            body.assign(part);
                        }
                        headers.emplace_back("content-length", std::to_string(body.size()));
                    }
                    else
                    {
                        json::object data;
                        if (op == Operation::begin)
                        {
                            path = "/service/file/uploads/begin";
                            data = {
                                { "requestId",                 t.task_},
                                { "directory",            t.directory_},
                                {  "fileName",                 t.name_},
                                {  "fileSize", std::to_string(t.size_)},
                                { "confirmed",            t.confirmed_},
                                {"digestMode",             "STREAMING"}
                            };
                            if (t.delta_)
                                data["delta"] = true;
                        }
                        else
                        {
                            data["uploadId"] = tx::hex(t.id_);
                            if (op == Operation::signatures)
                            {
                                path = "/service/file/uploads/delta/signatures";
                                data["firstBlock"] = std::to_string(x.first_block_);
                            }
                            else if (op == Operation::commit)
                            {
                                path = "/service/file/uploads/commit";
                                data["sha256"] = tx::hex(t.digest_);
                            }
                            else
                                path = op == Operation::status ? "/service/file/uploads/status"
                                                               : "/service/file/uploads/abort";
                        }
                        body = json::serialize(data);
                        headers.emplace_back("content-type", "application/json");
                        headers.emplace_back("content-length", std::to_string(body.size()));
                    }

                    auto conn = co_await session_->ensureConnected(options_, port_);
                    std::shared_ptr<core::http3::ClientStreamHandle> stream;
                    try
                    {
                        if (op != Operation::capabilities && op != Operation::status &&
                            op != Operation::signatures)
                            attempt_.write_submitted_ = true;
                        if (streaming)
                        {
                            stream =
                                conn->openStreamingStream(method, authority_, path, headers, false);
                            std::uint64_t sent = 0ULL;
                            while (sent < t.size_)
                            {
                                x.check();
                                std::size_t block = 1024UZ * 1024UZ;
                                std::optional<tx::RateGrant> grant;
                                if (options_.flow_.limited())
                                {
                                    grant.emplace(co_await options_.flow_.acquire(
                                        std::min<std::uint64_t>(block, t.size_ - sent),
                                        options_.stop_));
                                    block = grant->size();
                                }
                                const std::string_view bytes = co_await x.read(block);
                                if (grant)
                                    grant->commit(bytes.size());
                                sent += bytes.size();
                                co_await stream->asyncWriteData(
                                    std::span(reinterpret_cast<const std::byte*>(bytes.data()),
                                              bytes.size()),
                                    sent == t.size_, options_.stop_);
                                x.progress("sending", sent, 0);
                            }
                            if (t.size_ == 0ULL)
                                co_await stream->asyncWriteData({}, true, options_.stop_);
                        }
                        else if (body.size() > 64UZ * 1024UZ)
                        {
                            stream =
                                conn->openStreamingStream(method, authority_, path, headers, false);
                            std::size_t sent = 0UZ;
                            while (sent < body.size())
                            {
                                x.check();
                                std::size_t block =
                                    std::min<std::size_t>(1024UZ * 1024UZ, body.size() - sent);
                                std::optional<tx::RateGrant> grant;
                                if (options_.flow_.limited())
                                {
                                    grant.emplace(
                                        co_await options_.flow_.acquire(block, options_.stop_));
                                    block = grant->size();
                                }
                                if (grant)
                                    grant->commit(block);
                                const bool eof = (sent + block == body.size());
                                co_await stream->asyncWriteData(
                                    std::span(
                                        reinterpret_cast<const std::byte*>(body.data() + sent),
                                        block),
                                    eof, options_.stop_);
                                sent += block;
                                if (!t.delta_ && op == Operation::write)
                                    x.progress("sending", x.source_->offset() + sent,
                                               x.source_->offset());
                            }
                        }
                        else
                        {
                            stream = conn->openStream(method, authority_, path, headers,
                                                      std::move(body));
                        }
                        const auto resp = co_await stream->asyncReadHeaders(options_.stop_);
                        if (op == Operation::capabilities && resp.status_code_ != 200U)
                            attempt_.response_started_ = true;
                        const auto resp_body =
                            co_await readAllBody(*stream, 512UZ * 1024UZ, options_.stop_);
                        stream->close();
                        const unsigned code = resp.status_code_;
                        if (code == 404U && op == Operation::capabilities)
                        {
                            Reply legacy;
                            legacy.ordinary_ = true;
                            co_return legacy;
                        }
                        mapUploadStatus(code, resp_body, op);
                        auto doc = json::parse(resp_body);
                        if (op == Operation::signatures)
                        {
                            if (jsonNumber(doc.at("firstBlock")) != x.first_block_)
                                throw std::runtime_error("Invalid signature offset");
                            Reply page;
                            page.size_ = jsonNumber(doc.at("basisSize"));
                            auto raw = jsonText(doc.at("signatures"));
                            page.signatures_ = tx::binary(raw, raw.size() / 2);
                            co_return page;
                        }
                        if (op == Operation::ordinary)
                        {
                            if (doc == false)
                                throw tx::UploadError(tx::Issue::exists, "File already exists");
                            if (doc != true)
                                throw std::runtime_error("Invalid ordinary upload response");
                            Reply ok;
                            ok.state_ = "UPLOADED";
                            ok.size_ = ok.offset_ = t.size_;
                            co_return ok;
                        }
                        co_return decodeReply(op, doc);
                    }
                    catch (const tx::UploadError&)
                    {
                        if (stream)
                            stream->close();
                        throw;
                    }
                    catch (const tx::Retryable&)
                    {
                        if (stream)
                            stream->close();
                        session_->invalidate(conn);
                        throw;
                    }
                    catch (const std::invalid_argument&)
                    {
                        if (stream)
                            stream->close();
                        throw;
                    }
                    catch (const boost::system::system_error& e)
                    {
                        if (stream)
                            stream->close();
                        session_->invalidate(conn);
                        if (options_.stop_.stop_requested() ||
                            e.code() == asio::error::operation_aborted)
                            throw;
                        throw tx::Retryable("HTTP/3 upload exchange failed");
                    }
                    catch (const std::runtime_error&)
                    {
                        if (stream)
                            stream->close();
                        throw;
                    }
                }
        };
    } // namespace

    auto makeUploadSession() -> std::shared_ptr<UploadSession>
    {
        return std::make_shared<UploadSession>();
    }

    auto discoverUploadPort(const client::ClientOptions& options, const std::string& token,
                            std::shared_ptr<UploadSession>& session)
        -> cobalt::task<std::optional<std::uint16_t>>
    {
        if (!session)
            session = std::make_shared<UploadSession>();
        co_return co_await session->discover(options, token, true);
    }

    auto probeUploadPort(const client::ClientOptions& options, const std::string& token,
                         Session& session) -> boost::cobalt::task<Session::Port>
    {
        if (options.outbound_.type_ != service::generic::network::tcp::ProxyType::direct)
            co_return std::nullopt;
        const auto port = co_await discoverPort(options, token);
        if (!port)
            co_return std::nullopt;
        std::shared_ptr<core::http3::ClientSession> conn;
        bool response_started = false;
        try
        {
            conn = co_await session.ensureConnected(options, *port);
            const auto origin = boost::urls::parse_uri(options.server_).value();
            std::vector<std::pair<std::string, std::string>> headers{
                {"username", options.username_},
                {   "token",             token},
            };
            auto stream = conn->openStream("GET", origin.encoded_authority(),
                                           "/service/capabilities", headers);
            const auto resp = co_await stream->asyncReadHeaders(options.stop_);
            response_started = true;
            const auto body = co_await readAllBody(*stream, 512UZ * 1024UZ, options.stop_);
            stream->close();
            if (resp.status_code_ == 404U)
                co_return std::nullopt;
            if (resp.status_code_ != 200U)
                throw std::runtime_error("HTTP/3 discovery HTTP " +
                                         std::to_string(resp.status_code_));
            boost::system::error_code ec;
            const auto doc = json::parse(body, ec);
            if (ec || !doc.is_object())
                throw std::runtime_error("Invalid HTTP/3 capability response");
            const auto* h3 = doc.as_object().if_contains("http3");
            if (!h3)
                co_return std::nullopt;
            if (!h3->is_object())
                throw std::runtime_error("Invalid HTTP/3 capability");
            const auto& obj = h3->as_object();
            const auto* ver = obj.if_contains("version");
            const auto* up = obj.if_contains("upload");
            const auto* p = obj.if_contains("port");
            if (!ver || !ver->is_int64())
                throw std::runtime_error("Invalid HTTP/3 version");
            if (ver->as_int64() != 1 || !up || (up->is_bool() && !up->as_bool()))
                co_return std::nullopt;
            if (!up->is_bool() || !p || !p->is_int64() || p->as_int64() <= 0 ||
                p->as_int64() > 65535)
                throw std::runtime_error("Invalid HTTP/3 upload capability");
            co_return *port;
        }
        catch (const core::http3::Failure& failure)
        {
            if (response_started || !failure.unavailable() || options.stop_.stop_requested() ||
                options.protocol_ != client::Protocol::http3_auto)
                throw;
            co_return std::nullopt;
        }
    }

    auto lookupArchive(const client::ClientOptions& options, const std::string& token,
                       const std::string& id, std::shared_ptr<UploadSession>& session,
                       std::uint16_t port, Attempt& attempt) -> cobalt::task<tx::ArchiveStatus>
    {
        if (!session)
            session = std::make_shared<UploadSession>();
        auto conn = co_await session->ensureConnected(options, port);
        const auto origin = boost::urls::parse_uri(options.server_).value();
        auto body = json::serialize(json::object{
            {"receiptId", tx::hex(id)}
        });
        std::vector<std::pair<std::string, std::string>> headers{
            {      "username",           options.username_},
            {         "token",                       token},
            {  "content-type",          "application/json"},
            {"content-length", std::to_string(body.size())},
        };
        auto stream =
            conn->openStream("POST", origin.encoded_authority(),
                             "/service/file/upload/archive/receipt", headers, std::move(body));
        const auto resp = co_await stream->asyncReadHeaders(options.stop_);
        attempt.response_started_ = true;
        const auto resp_body = co_await readAllBody(*stream, 512UZ * 1024UZ, options.stop_);
        stream->close();
        const unsigned code = resp.status_code_;
        if (code == 503U || code == 502U || code == 504U || code == 429U)
            throw tx::Retryable("Archive receipt temporarily unavailable");
        if (code != 200U)
            throw std::runtime_error("Archive receipt HTTP/3 " + std::to_string(code));
        co_return decodeArchiveStatus(json::parse(resp_body), id);
    }

    auto upload(Transfer& transfer, const client::Request& request, const std::string& token,
                std::shared_ptr<UploadSession>& session, std::uint16_t port, Attempt& attempt)
        -> cobalt::task<client::Result>
    {
        if (!session)
            session = std::make_shared<UploadSession>();
        UploadPeer peer(transfer.options_, token, session, port, attempt);
        auto result = co_await tx::runUpload(pro::make_proxy_view<tx::UploadTransport>(peer),
                                             transfer, request);
        co_return result;
    }
} // namespace netdisk::service::http3
