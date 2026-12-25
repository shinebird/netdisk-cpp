#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "ArchiveUploadClient.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadStream.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTask.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <charconv>
#include <chrono>
#include <cstring>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/uses_executor.hpp>
#include <boost/asio/write.hpp>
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
        namespace beast = boost::beast;
        namespace wire = beast::http;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        using tx::Operation;
        using tx::Reply;
        using tx::Transfer;
        using Header = wire::request<wire::empty_body>;

        auto text(const json::value& value) -> std::string
        {
            return std::string(value.as_string());
        }
        auto number(const json::value& value) -> std::uint64_t
        {
            const auto& s = value.as_string();
            std::uint64_t n{};
            auto end = s.data() + s.size();
            const auto r = std::from_chars(s.data(), end, n);
            if (r.ec != std::errc{} || r.ptr != end)
                throw std::runtime_error("Invalid upload length");
            return n;
        }
        void decodeDelta(const json::value& doc, Reply& r)
        {
            if (auto d = doc.try_at("delta"))
            {
                if (d->at("version") != 1)
                    throw std::runtime_error("Invalid delta version");
                r.delta_.enabled_ = true;
                r.delta_.fallback_ = d->at("fallback").as_bool();
                r.delta_.reused_ = number(d->at("reusedBytes"));
                r.delta_.literal_ = number(d->at("literalBytes"));
                r.delta_.signatures_ = number(d->at("signatureBytes"));
                auto digest = text(d->at("sourceSha256"));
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
            for (auto& op : x.slices_)
            {
                add(op.copy_ ? op.source_offset_ : UINT64_MAX);
                add(op.length_);
                if (!op.copy_)
                    data.append(x.source_->data().substr(op.output_offset_ - x.source_->offset(),
                                                         op.length_));
            }
            return data;
        }
        auto receipt(const json::value& doc) -> Reply
        {
            Reply r;
            r.state_ = "COMMITTED";
            decodeDelta(doc, r);
            r.id_ = tx::binary(text(doc.at("uploadId")), 16);
            r.size_ = r.offset_ = number(doc.at("bytesWritten"));
            r.digest_ = tx::binary(text(doc.at("sha256")), 32);
            r.committed_ = doc.at("committedAtMs").as_int64();
            return r;
        }
        auto decode(Operation op, const json::value& doc) -> Reply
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
                return receipt(doc);
            r.state_ = text(doc.at("state"));
            decodeDelta(doc, r);
            r.id_ = tx::binary(text(doc.at("uploadId")), 16);
            r.directory_ = text(doc.at("directory"));
            r.name_ = text(doc.at("fileName"));
            r.size_ = number(doc.at("fileSize"));
            r.offset_ = number(doc.at("committedOffset"));
            r.verified_ = number(doc.at("verifiedBytes"));
            r.prefix_ = tx::binary(text(doc.at("prefixSha256")), 32);
            if (auto p = doc.try_at("receipt"))
            {
                auto original = receipt(*p);
                if (original.id_ != r.id_ || original.size_ != r.size_)
                    throw std::runtime_error("Wrong receipt");
                r.committed_ = original.committed_;
                r.digest_ = std::move(original.digest_);
            }
            return r;
        }
        class Peer
        {
                const client::ClientOptions& options_;
                cobalt::executor executor_;
                std::string authority_;
                utils::ssl::ClientTLS tls_;
                std::unique_ptr<TransferConnection> connection_;
                std::stop_source stop_;
                std::stop_token user_stop_;
                beast::flat_buffer input_;
                static constexpr std::size_t kStreamChunkCap = 1024U * 1024U;
                static constexpr std::size_t kStreamSlots = 8;
                struct FramedPart
                {
                        std::vector<core::http::detail::ChunkBuffer> chunks_;
                        std::vector<std::size_t> lens_;
                        utils::Sha256 hash_;
                        std::string digest_;
                        std::uint64_t off_{};
                        std::uint64_t total_{};
                        bool ok_{};
                        FramedPart()
                        {
                            chunks_.reserve(kStreamSlots);
                            for (std::size_t i = 0; i < kStreamSlots; ++i)
                                chunks_.emplace_back(i == 0 ? kStreamChunkCap + 48U
                                                            : kStreamChunkCap);
                            lens_.reserve(kStreamSlots);
                        }
                };
                std::array<std::shared_ptr<FramedPart>, 2> stream_pool_;

            public:
                Peer(cobalt::executor ex, const client::ClientOptions& options)
                    : options_(options), executor_(std::move(ex)), tls_(true, options.trust_),
                      user_stop_(options.stop_)
                {
                    auto url = boost::urls::parse_uri(options.server_).value();
                    if (url.scheme_id() != boost::urls::scheme::https || url.has_userinfo() ||
                        url.host().empty() || url.has_query() || url.has_fragment() ||
                        (!url.encoded_path().empty() && url.encoded_path() != "/") ||
                        (url.has_port() && !url.port_number()))
                        throw std::invalid_argument("Expected https://host[:port]");
                    authority_ = url.encoded_authority();
                }
                auto connected() const -> bool { return connection_ != nullptr; }

                void disconnect()
                {
                    connection_.reset();
                    input_.consume(input_.size());
                }

                auto streamUpload(Transfer& x, const std::string& token) -> cobalt::task<Reply>
                {
                    if (!connection_)
                    {
                        stop_ = std::stop_source{};
                        connection_ = std::make_unique<TransferConnection>(
                            executor_, tls_, boost::urls::parse_authority(authority_).value(),
                            stop_.get_token(), 1028 * 1024);
                    }
                    std::stop_callback cancel(user_stop_, [source = stop_]() mutable
                                              { source.request_stop(); });
                    auto& socket = connection_->stream();
                    if (!socket.next_layer().is_open())
                        co_await connection_->connect(true, options_.outbound_);
                    const auto& t = x.task_;
                    const auto start_off = x.source_->offset();
                    Header header(wire::verb::post, "/service/file/uploads/write", 11);
                    header.set(wire::field::host, authority_);
                    header.set("username", x.options_.username_);
                    header.set("Token", token);
                    header.set("Upload-Id", tx::hex(t.id_));
                    header.set("Upload-Offset", std::to_string(start_off));
                    header.set("Upload-Stream", "1");
                    header.set(wire::field::content_type, "application/octet-stream");
                    header.chunked(true);
                    wire::request_serializer<wire::empty_body> hwriter(header);
                    co_await wire::async_write_header(socket, hwriter, cobalt::use_op);
                    if (!options_.flow_.limited())
                    {
                        for (auto& slot : stream_pool_)
                            if (!slot)
                                slot = std::make_shared<FramedPart>();
                        struct Pending
                        {
                                std::uint64_t end_{};
                                utils::Sha256 hash_;
                                std::string digest_;
                        };
                        std::deque<Pending> inflight;
                        Reply last_reply;
                        std::exception_ptr rd_err;
                        bool rd_done = false;
                        asio::steady_timer wake(executor_);
                        wake.expires_at(asio::steady_timer::time_point::max());
                        const auto conn_ex = co_await cobalt::this_coro::executor;
                        auto reader = [&](asio::executor_arg_t,
                                          cobalt::executor) -> cobalt::promise<void>
                        {
                            try
                            {
                                wire::response_parser<wire::buffer_body> rp;
                                rp.body_limit(1024ULL * 1024 * 64);
                                co_await wire::async_read_header(socket, input_, rp,
                                                                 cobalt::use_op);
                                if (rp.get().result_int() != 200)
                                    throw std::runtime_error("Stream HTTP " +
                                                             std::to_string(rp.get().result_int()));
                                std::string acc;
                                std::string buf(64 * 1024, '\0');
                                auto& b = rp.get().body();
                                while (!rp.is_done())
                                {
                                    b.data = buf.data();
                                    b.size = buf.size();
                                    auto [ec, used] = co_await wire::async_read_some(
                                        socket, input_, rp, asio::as_tuple(cobalt::use_op));
                                    if (ec && ec != wire::error::need_buffer)
                                        throw boost::system::system_error(ec);
                                    acc.append(buf.data(), buf.size() - b.size);
                                    while (true)
                                    {
                                        auto nl = acc.find('\n');
                                        if (nl == std::string::npos)
                                            break;
                                        auto line = std::string_view(acc).substr(0, nl);
                                        if (!line.empty())
                                        {
                                            auto doc = json::parse(line);
                                            auto r = decode(Operation::write, doc);
                                            if (inflight.empty() ||
                                                r.offset_ != inflight.front().end_ ||
                                                r.prefix_ != inflight.front().digest_)
                                                throw std::runtime_error("Bad stream ACK");
                                            auto item = std::move(inflight.front());
                                            inflight.pop_front();
                                            x.source_->acceptStream(
                                                item.end_, std::move(item.hash_), item.digest_);
                                            x.progress("confirmed", r.offset_, r.offset_);
                                            last_reply = std::move(r);
                                            wake.cancel();
                                        }
                                        acc.erase(0, nl + 1);
                                    }
                                }
                                if (!rp.keep_alive() || input_.size())
                                    disconnect();
                            }
                            catch (...)
                            {
                                rd_err = std::current_exception();
                                wake.cancel();
                            }
                            rd_done = true;
                        };
                        auto rd = reader(asio::executor_arg, conn_ex);
                        auto put_u64 = [](char* p, std::uint64_t v)
                        {
                            for (int i = 0; i < 8; ++i)
                                p[i] = static_cast<char>((v >> (i * 8)) & 0xFF);
                        };
                        auto fill_part = [](FramedPart& part, tx::UploadSource* source,
                                            std::uint64_t off, utils::Sha256 base)
                        {
                            std::array<std::span<char>, kStreamSlots> spans{};
                            for (std::size_t i = 0; i < kStreamSlots; ++i)
                            {
                                auto pay = part.chunks_[i].payload();
                                spans[i] = i == 0 ? pay.subspan(48) : pay;
                            }
                            auto [total, hd] = source->readInto(off, spans, std::move(base), true);
                            part.off_ = off;
                            part.total_ = total;
                            part.hash_ = std::move(hd.first);
                            part.digest_ = std::move(hd.second);
                            part.lens_.clear();
                            std::uint64_t rem = total;
                            for (std::size_t i = 0; i < kStreamSlots && rem; ++i)
                            {
                                const auto take = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(rem, spans[i].size()));
                                part.lens_.push_back(take);
                                rem -= take;
                            }
                            part.ok_ = true;
                        };
                        int cur_idx = 0;
                        {
                            auto& p0 = *stream_pool_[cur_idx];
                            const auto first_data = x.source_->data();
                            p0.off_ = start_off;
                            p0.total_ = first_data.size();
                            p0.hash_ = x.source_->cloneCandidate();
                            p0.digest_ = x.source_->part();
                            p0.lens_.clear();
                            std::size_t pos = 0;
                            for (std::size_t i = 0; i < kStreamSlots && pos < first_data.size();
                                 ++i)
                            {
                                auto pay = p0.chunks_[i].payload();
                                auto dst = i == 0 ? pay.subspan(48) : pay;
                                const auto take = std::min(dst.size(), first_data.size() - pos);
                                std::memcpy(dst.data(), first_data.data() + pos, take);
                                p0.lens_.push_back(take);
                                pos += take;
                            }
                            (void)x.source_->takeBlock();
                            p0.ok_ = true;
                        }
                        std::optional<cobalt::promise<void>> pf_task;
                        std::exception_ptr wr_err;
                        try
                        {
                            while (true)
                            {
                                while (inflight.size() >= tx::StreamWindow::max_inflight &&
                                       !rd_err && !rd_done)
                                {
                                    wake.expires_at(asio::steady_timer::time_point::max());
                                    boost::system::error_code ec;
                                    co_await wake.async_wait(
                                        asio::redirect_error(cobalt::use_op, ec));
                                }
                                if (rd_err)
                                    std::rethrow_exception(rd_err);
                                auto& cur = *stream_pool_[cur_idx];
                                const auto next_off = cur.off_ + cur.total_;
                                inflight.push_back(
                                    Pending{next_off, std::move(cur.hash_), cur.digest_});
                                const bool has_next = next_off < t.size_;
                                const bool can_pf =
                                    has_next &&
                                    (t.size_ - next_off) >= tx::StreamWindow::short_tail_bytes;
                                const int next_idx = 1 - cur_idx;
                                auto next_part = stream_pool_[next_idx];
                                next_part->ok_ = false;
                                if (can_pf)
                                {
                                    auto base_clone = inflight.back().hash_.clone();
                                    auto* source = x.source_.get();
                                    auto* workers = &x.workers_;
                                    auto stop = options_.stop_;
                                    auto launch =
                                        [workers, source, next_off, next_part,
                                         base = std::move(base_clone), stop, fill_part](
                                            asio::executor_arg_t,
                                            cobalt::executor) mutable -> cobalt::promise<void>
                                    {
                                        auto job = [source, next_off, next_part,
                                                    b = std::move(base), fill_part]() mutable
                                        { fill_part(*next_part, source, next_off, std::move(b)); };
                                        try
                                        {
                                            co_await core::work::run(*workers,
                                                                     core::work::WorkKind::file,
                                                                     std::move(job), stop);
                                        }
                                        catch (...)
                                        {
                                        }
                                    };
                                    pf_task.emplace(launch(asio::executor_arg, conn_ex));
                                }
                                {
                                    auto pay0 = cur.chunks_[0].payload();
                                    put_u64(pay0.data(), cur.off_);
                                    put_u64(pay0.data() + 8, cur.total_);
                                    std::memcpy(pay0.data() + 16, cur.digest_.data(), 32);
                                }
                                for (std::size_t i = 0; i < cur.lens_.size(); ++i)
                                {
                                    x.check();
                                    const auto frame_len =
                                        i == 0 ? 48U + cur.lens_[0] : cur.lens_[i];
                                    auto framed = cur.chunks_[i].frame(frame_len);
                                    co_await asio::async_write(
                                        socket, framed,
                                        core::http::detail::WriteRemaining(framed.size()),
                                        cobalt::use_op);
                                }
                                if (pf_task)
                                {
                                    co_await *pf_task;
                                    pf_task.reset();
                                }
                                if (!has_next)
                                    break;
                                if (!can_pf)
                                {
                                    auto base_clone = inflight.back().hash_.clone();
                                    auto* source = x.source_.get();
                                    auto job = [source, next_off, next_part,
                                                b = std::move(base_clone), fill_part]() mutable
                                    { fill_part(*next_part, source, next_off, std::move(b)); };
                                    co_await core::work::run(x.workers_, core::work::WorkKind::file,
                                                             std::move(job), options_.stop_);
                                }
                                if (!next_part->ok_)
                                    throw std::runtime_error("Prefetch failed");
                                cur_idx = next_idx;
                            }
                            auto& end_chunk = stream_pool_[cur_idx]->chunks_[0];
                            std::memset(end_chunk.payload().data(), 0, 16);
                            auto eframed = end_chunk.frame(16);
                            co_await asio::async_write(
                                socket, eframed, core::http::detail::WriteRemaining(eframed.size()),
                                cobalt::use_op);
                            auto zframed = end_chunk.frame(0);
                            co_await asio::async_write(
                                socket, zframed, core::http::detail::WriteRemaining(zframed.size()),
                                cobalt::use_op);
                        }
                        catch (...)
                        {
                            wr_err = std::current_exception();
                            disconnect();
                        }
                        if (pf_task)
                        {
                            co_await *pf_task;
                            pf_task.reset();
                        }
                        co_await rd;
                        if (wr_err)
                            std::rethrow_exception(wr_err);
                        if (rd_err)
                            std::rethrow_exception(rd_err);
                        if (!inflight.empty())
                            throw tx::Retryable("Incomplete stream ACKs");
                        co_return last_reply;
                    }
                    tx::StreamWindow win(x);
                    Reply last_reply;
                    std::exception_ptr rd_err;
                    bool rd_done = false;
                    asio::steady_timer wake(executor_);
                    wake.expires_at(asio::steady_timer::time_point::max());
                    static constexpr std::size_t kChunkCap = 1024U * 1024U;
                    core::http::detail::ChunkBuffer cbuf(kChunkCap);
                    auto send_framed = [&](std::size_t size) -> cobalt::task<void>
                    {
                        auto framed = cbuf.frame(size);
                        co_await asio::async_write(
                            socket, framed, core::http::detail::WriteRemaining(framed.size()),
                            cobalt::use_op);
                    };
                    const auto conn_ex = co_await cobalt::this_coro::executor;
                    auto reader = [&](asio::executor_arg_t,
                                      cobalt::executor) -> cobalt::promise<void>
                    {
                        try
                        {
                            wire::response_parser<wire::buffer_body> rp;
                            rp.body_limit(1024ULL * 1024 * 64);
                            co_await wire::async_read_header(socket, input_, rp, cobalt::use_op);
                            if (rp.get().result_int() != 200)
                                throw std::runtime_error("Stream HTTP " +
                                                         std::to_string(rp.get().result_int()));
                            std::string acc;
                            std::string buf(64 * 1024, '\0');
                            auto& b = rp.get().body();
                            while (!rp.is_done())
                            {
                                b.data = buf.data();
                                b.size = buf.size();
                                auto [ec, used] = co_await wire::async_read_some(
                                    socket, input_, rp, asio::as_tuple(cobalt::use_op));
                                if (ec && ec != wire::error::need_buffer)
                                    throw boost::system::system_error(ec);
                                acc.append(buf.data(), buf.size() - b.size);
                                while (true)
                                {
                                    auto nl = acc.find('\n');
                                    if (nl == std::string::npos)
                                        break;
                                    auto line = std::string_view(acc).substr(0, nl);
                                    if (!line.empty())
                                    {
                                        auto doc = json::parse(line);
                                        auto r = decode(Operation::write, doc);
                                        win.acceptAck(r.offset_, r.prefix_);
                                        last_reply = std::move(r);
                                        wake.cancel();
                                    }
                                    acc.erase(0, nl + 1);
                                }
                            }
                            if (!rp.keep_alive() || input_.size())
                                disconnect();
                        }
                        catch (...)
                        {
                            rd_err = std::current_exception();
                            wake.cancel();
                        }
                        rd_done = true;
                    };
                    auto rd = reader(asio::executor_arg, conn_ex);
                    auto put_u64 = [](char* p, std::uint64_t v)
                    {
                        for (int i = 0; i < 8; ++i)
                            p[i] = static_cast<char>((v >> (i * 8)) & 0xFF);
                    };
                    std::exception_ptr wr_err;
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
                            auto dst = cbuf.payload();
                            put_u64(dst.data(), cur_off);
                            put_u64(dst.data() + 8, cur_data.size());
                            std::memcpy(dst.data() + 16, cur_dig.data(), 32);
                            std::size_t first_take =
                                std::min<std::size_t>(kChunkCap - 48U, cur_data.size());
                            x.check();
                            std::optional<tx::RateGrant> first_grant;
                            if (options_.flow_.limited() && first_take)
                            {
                                first_grant.emplace(
                                    co_await options_.flow_.acquire(first_take, options_.stop_));
                                first_take = first_grant->size();
                            }
                            if (first_grant)
                                first_grant->commit(first_take);
                            std::memcpy(dst.data() + 48, cur_data.data(), first_take);
                            co_await send_framed(48U + first_take);
                            std::size_t sent = first_take;
                            while (sent < cur_data.size())
                            {
                                x.check();
                                std::size_t blk =
                                    std::min<std::size_t>(kChunkCap, cur_data.size() - sent);
                                std::optional<tx::RateGrant> grant;
                                if (options_.flow_.limited())
                                {
                                    grant.emplace(
                                        co_await options_.flow_.acquire(blk, options_.stop_));
                                    blk = grant->size();
                                }
                                if (grant)
                                    grant->commit(blk);
                                std::memcpy(dst.data(), cur_data.data() + sent, blk);
                                co_await send_framed(blk);
                                sent += blk;
                            }
                        }
                        while (co_await win.advance(options_.stop_));
                        auto dst = cbuf.payload();
                        std::memset(dst.data(), 0, 16);
                        co_await send_framed(16);
                        co_await send_framed(0);
                    }
                    catch (...)
                    {
                        wr_err = std::current_exception();
                        disconnect();
                    }
                    co_await win.waitPrefetch();
                    co_await rd;
                    if (wr_err)
                        std::rethrow_exception(wr_err);
                    if (rd_err)
                        std::rethrow_exception(rd_err);
                    if (!win.empty())
                        throw tx::Retryable("Incomplete stream ACKs");
                    co_return last_reply;
                }
                auto request(Header& header, std::string_view body, Transfer* x = nullptr)
                    -> cobalt::task<wire::response<wire::string_body>>
                {
                    if (user_stop_.stop_requested())
                        throw std::runtime_error("Transfer stopped");
                    // Only the first capability GET of the next file can use an idle socket.
                    const bool probe = header.method() == wire::verb::get &&
                                       header.target() == "/service/capabilities";
                    for (bool retry = probe && connected();; retry = false)
                    {
                        wire::response_parser<wire::string_body> response;
                        response.body_limit(512 * 1024);
                        try
                        {
                            co_await send(header, body, x, response);
                            if (!response.keep_alive() || input_.size())
                                disconnect();
                            co_return response.release();
                        }
                        catch (const boost::system::system_error& e)
                        {
                            const bool stale = retry && !response.got_some() && !input_.size() &&
                                               idleDisconnect(e.code());
                            disconnect();
                            if (user_stop_.stop_requested())
                                throw std::runtime_error("Transfer stopped");
                            if (!stale)
                                throw tx::Retryable("HTTPS exchange failed");
                        }
                    }
                }

            private:
                auto send(Header& header, std::string_view body, Transfer* x,
                          wire::response_parser<wire::string_body>& response) -> cobalt::task<void>
                {
                    if (!connection_)
                    {
                        stop_ = std::stop_source{};
                        connection_ = std::make_unique<TransferConnection>(
                            executor_, tls_, boost::urls::parse_authority(authority_).value(),
                            stop_.get_token(), 1028 * 1024);
                    }
                    std::stop_callback cancel(user_stop_, [source = stop_]() mutable
                                              { source.request_stop(); });
                    asio::steady_timer deadline(executor_);
                    // A signature page shares the server's outgoing data budget.
                    if (!x && header.target() != "/service/file/uploads/delta/signatures")
                    {
                        deadline.expires_after(std::chrono::seconds(60));
                        deadline.async_wait(
                            [source = stop_](boost::system::error_code ec) mutable
                            {
                                if (!ec)
                                    source.request_stop();
                            });
                    }
                    auto& socket = connection_->stream();
                    if (!socket.next_layer().is_open())
                        co_await connection_->connect(true, options_.outbound_);
                    header.set(wire::field::host, authority_);
                    wire::request_serializer<wire::empty_body> writer(header);
                    co_await wire::async_write_header(socket, writer, cobalt::use_op);
                    const bool ordinary = x && body.empty();
                    std::uint64_t sent = 0;
                    while (ordinary ? sent < x->task_.size_ : sent < body.size())
                    {
                        if (x)
                            x->check();
                        std::size_t block = 1024 * 1024;
                        std::optional<tx::RateGrant> grant;
                        if (x && options_.flow_.limited())
                        {
                            grant.emplace(co_await options_.flow_.acquire(
                                std::min<std::uint64_t>(
                                    block, (ordinary ? x->task_.size_ : body.size()) - sent),
                                options_.stop_));
                            block = grant->size();
                        }
                        std::string_view bytes;
                        if (ordinary)
                            bytes = co_await x->read(block);
                        else
                            bytes = body.substr(static_cast<std::size_t>(sent), block);
                        if (grant)
                            grant->commit(bytes.size());
                        sent += co_await asio::async_write(
                            socket, asio::buffer(bytes),
                            core::http::detail::WriteRemaining(bytes.size()), cobalt::use_op);
                        if (x && !x->task_.delta_)
                        {
                            const auto start = ordinary ? 0 : x->source_->offset();
                            x->progress("sending", start + sent, start);
                        }
                    }
                    co_await wire::async_read(socket, input_, response, cobalt::use_op);
                }
        };
        struct Client
        {
                Peer& peer_;
                const std::string& token_;
                auto exchange(Operation op, Transfer& x) -> cobalt::task<Reply>
                {
                    const auto& t = x.task_;
                    Header header;
                    header.method(op == Operation::capabilities ? wire::verb::get
                                                                : wire::verb::post);
                    header.version(11);
                    header.set("username", x.options_.username_);
                    header.set("Token", token_);
                    std::string control;
                    std::string_view body;
                    Transfer* file = nullptr;
                    if (op == Operation::write && !t.delta_ && x.prefix_digest_ && x.stream_upload_)
                        co_return co_await peer_.streamUpload(x, token_);
                    if (op == Operation::capabilities)
                        header.target("/service/capabilities");
                    else if (op == Operation::ordinary)
                    {
                        header.target("/service/file/upload");
                        header.set("info",
                                   json::serialize(json::object{
                                       {     "path", utils::url::encodeBase64(t.directory_).value()},
                                       { "fileName",      utils::url::encodeBase64(t.name_).value()},
                                       {     "size",                                        t.size_},
                                       {"confirmed",                                   t.confirmed_}
                        }));
                        header.content_length(t.size_);
                        file = &x;
                    }
                    else if (op == Operation::write)
                    {
                        file = &x;
                        body = x.source_->data();
                        header.target("/service/file/uploads/write");
                        header.set(wire::field::content_type, "application/octet-stream");
                        header.set("Upload-Id", tx::hex(t.id_));
                        header.set("Upload-Offset", std::to_string(x.source_->offset()));
                        header.set("Upload-Part-Length", std::to_string(body.size()));
                        header.set(x.prefix_digest_ ? "Upload-Prefix-SHA256" : "Upload-Part-SHA256",
                                   tx::hex(x.source_->part()));
                        if (t.delta_)
                        {
                            header.target("/service/file/uploads/delta/write");
                            header.set("Upload-Delta-Mode", x.cursor_ ? "copy" : "literal");
                            if (x.cursor_)
                                header.set("Upload-Source-SHA256", tx::hex(x.plan_->digest_));
                            control = deltaBody(x);
                            body = control;
                        }
                        header.content_length(body.size());
                    }
                    else
                    {
                        json::object data;
                        if (op == Operation::begin)
                        {
                            header.target("/service/file/uploads/begin");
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
                                header.target("/service/file/uploads/delta/signatures");
                                data["firstBlock"] = std::to_string(x.first_block_);
                            }
                            else if (op == Operation::commit)
                            {
                                header.target("/service/file/uploads/commit");
                                data["sha256"] = tx::hex(t.digest_);
                            }
                            else
                                header.target(op == Operation::status
                                                  ? "/service/file/uploads/status"
                                                  : "/service/file/uploads/abort");
                        }
                        control = json::serialize(data);
                        body = control;
                        header.set(wire::field::content_type, "application/json");
                        header.content_length(body.size());
                    }
                    auto response = co_await peer_.request(header, body, file);
                    const auto code = response.result_int();
                    if (code == 404 && op == Operation::capabilities)
                    {
                        Reply legacy;
                        legacy.ordinary_ = true;
                        co_return legacy;
                    }
                    if (code == 401)
                        throw std::runtime_error("Login expired; sign in again");
                    if (code >= 500 || code == 408)
                        throw tx::Retryable("HTTPS server unavailable");
                    if (code == 400)
                        throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
                    if (code == 403)
                        throw tx::UploadError(tx::Issue::denied, "Upload denied");
                    if (code == 429)
                        throw tx::UploadError(tx::Issue::limit, "Upload limit exceeded");
                    if (code == 409)
                    {
                        boost::system::error_code ec;
                        auto detail = json::parse(response.body(), ec);
                        if (!ec && detail.try_at("error") && detail.at("error") == "Upload busy")
                            throw tx::Retryable("Upload busy");
                        if (!ec && detail.try_at("error") &&
                            detail.at("error") == "File already exists")
                            throw tx::UploadError(tx::Issue::exists, "File already exists");
                    }
                    if (code != 200)
                        throw std::runtime_error("Upload HTTP " + std::to_string(code));
                    auto doc = json::parse(response.body());
                    if (op == Operation::signatures)
                    {
                        if (number(doc.at("firstBlock")) != x.first_block_)
                            throw std::runtime_error("Invalid signature offset");
                        Reply page;
                        page.size_ = number(doc.at("basisSize"));
                        auto raw = text(doc.at("signatures"));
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
                    co_return decode(op, doc);
                }
        };
    } // namespace
    auto lookupArchive(const client::ClientOptions& options, const std::string& token,
                       const std::string& id) -> cobalt::task<tx::ArchiveStatus>
    {
        Peer peer(co_await cobalt::this_coro::executor, options);
        Header header(wire::verb::post, "/service/file/upload/archive/receipt", 11);
        header.set("username", options.username_);
        header.set("Token", token);
        header.set(wire::field::content_type, "application/json");
        auto body = json::serialize(json::object{
            {"receiptId", tx::hex(id)}
        });
        header.content_length(body.size());
        auto response = co_await peer.request(header, body);
        auto code = response.result_int();
        if (code == 503 || code == 502 || code == 504 || code == 429)
            throw tx::Retryable("Archive receipt temporarily unavailable");
        if (code != 200)
            throw std::runtime_error("Archive receipt HTTP " + std::to_string(code));
        auto doc = json::parse(response.body());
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
            out.published_ = number(*p);
        const auto& fields = doc.as_object();
        auto error = tx::receiptError(out.state_);
        if (out.state_ == tx::ReceiptState::failed && fields.contains("errorCode") &&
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
        if (out.state_ == committed || fields.contains("sha256") || fields.contains("fileCount") ||
            fields.contains("archiveSize") || fields.contains("extractedSize") ||
            fields.contains("directoryCount"))
            out.receipt_ = tx::ArchiveReceipt{
                number(doc.at("archiveSize")),
                number(doc.at("extractedSize")),
                number(doc.at("fileCount")),
                number(doc.at("directoryCount")),
                tx::binary(doc.at("sha256").as_string(), 32),
                linkwire::stats(doc),
                skipwire::stats(doc),
                false,
                {},
                fields.contains("incremental")
                    ? std::optional(decodeIncremental(doc.at("incremental").as_object()))
                    : std::nullopt};
        tx::validateStatus(out, id);
        co_return out;
    }
    auto checkArchivePeer(tx::ArchiveUploadTransfer& x, const std::string& token)
        -> cobalt::task<void>
    {
        Peer peer(co_await cobalt::this_coro::executor, x.options_);
        Header request(wire::verb::get, "/service/capabilities", 11);
        request.set("username", x.options_.username_);
        request.set("Token", token);
        auto response = co_await peer.request(request, {});
        if (response.result_int() != 200)
        {
            if (x.task_ && response.result_int() >= 400 && response.result_int() < 500)
                x.task_->rejected_ = true;
            throw std::runtime_error("Archive capabilities unavailable");
        }
        auto doc = json::parse(response.body());
        const auto* enabled = doc.as_object().if_contains("uploadArchive");
        if (enabled && *enabled == true && doc.at("version") == 1 &&
            (x.request_.conflict_ != utils::compression::ArchiveConflictPolicy::skip_identical ||
             skipwire::supports(doc, "skipIdentical")) &&
            (x.request_.conflict_ !=
                 utils::compression::ArchiveConflictPolicy::overwrite_if_different ||
             skipwire::supports(doc, "overwriteIfDifferent")) &&
            (x.request_.conflict_ != utils::compression::ArchiveConflictPolicy::skip ||
             skipwire::supports(doc)) &&
            (!x.plan_.links_ || linkwire::supports(doc.as_object().if_contains("archiveLinks"),
                                                   true, x.plan_.profile_->method_,
                                                   x.request_.links_ == linkwire::Mode::copy)))
        {
            for (const auto& p : doc.at("download").as_array())
            {
                if (std::string_view(p.at("method").as_string()) == x.plan_.profile_->method_ &&
                    std::string_view(p.at("codec").as_string()) == x.plan_.profile_->codec_ &&
                    p.at("minLevel").as_int64() <= x.plan_.level_ &&
                    p.at("maxLevel").as_int64() >= x.plan_.level_)
                {
                    if (auto* caps = doc.as_object().if_contains("archiveReceipts");
                        caps && caps->is_object() &&
                        caps->as_object().contains("retentionSeconds") &&
                        caps->at("retentionSeconds").to_number<std::uint64_t>())
                        x.enableReceipts(lookupArchive);
                    co_return;
                }
            }
        }
        if (x.task_)
            x.task_->rejected_ = true;
        throw std::runtime_error("Unsupported archive upload or compression profile");
    }
    auto login(const client::ClientOptions& options, const std::string& password)
        -> cobalt::task<std::string>
    {
        if (options.username_.empty() ||
            options.username_.find_first_of("\r\n") != std::string::npos)
            throw std::invalid_argument("Invalid username");
        Peer peer(co_await cobalt::this_coro::executor, options);
        Header header(wire::verb::post, "/login", 11);
        header.set(wire::field::content_type, "application/json");
        const auto data = json::serialize(json::object{
            {"username", options.username_},
            {"password",          password}
        });
        header.content_length(data.size());
        auto response = co_await peer.request(header, data);
        if (response.result_int() != 200)
            throw std::runtime_error("Login failed");
        auto doc = json::parse(response.body());
        if (doc.at("loginStatus") != "success")
            throw std::runtime_error("Login failed");
        auto token = text(doc.at("Token"));
        if (token.empty() || token.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Invalid login response");
        co_return token;
    }
    struct UploadSession : Peer
    {
            using Peer::Peer;
    };

    auto upload(Transfer& transfer, const client::Request& request, const std::string& token,
                std::shared_ptr<UploadSession>& session) -> cobalt::task<client::Result>
    {
        if (!session)
            session = std::make_shared<UploadSession>(co_await cobalt::this_coro::executor,
                                                      transfer.options_);
        Client peer{*session, token};
        auto result = co_await tx::runUpload(pro::make_proxy_view<tx::UploadTransport>(peer),
                                             transfer, request);
        if (!session->connected())
            session.reset();
        co_return result;
    }
} // namespace netdisk::service::http
