#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/FileDelta.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <array>
#include <charconv>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <boost/asio/uses_executor.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        namespace tx = service::transfer;
        namespace work = core::work;
        namespace json = boost::json;
        namespace http = boost::beast::http;
        using Status = http::status;
        struct StreamDone
        {
        };
        struct Reply
        {
                Status status_;
                std::string body_;
        };
        auto fail(Status status, std::string_view message) -> Reply
        {
            return {
                status, json::serialize(json::object{{"error", message}}
                 )
            };
        }
        auto failure() -> Reply
        {
            try
            {
                throw;
            }
            catch (const tx::UploadError& e)
            {
                using enum tx::Issue;
                switch (e.issue_)
                {
                case expired:
                    return fail(Status::gone, e.what());
                case denied:
                    return fail(Status::forbidden, e.what());
                case invalid:
                    return fail(Status::bad_request, e.what());
                case digest:
                    return fail(Status::unprocessable_entity, e.what());
                case missing:
                    return fail(Status::not_found, e.what());
                case limit:
                    return fail(Status::too_many_requests, e.what());
                case conflict:
                case uncertain:
                case exists:
                case busy:
                    return fail(Status::conflict, e.what());
                }
            }
            catch (const work::WorkException&)
            {
                return fail(Status::service_unavailable, "File service unavailable");
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::permission_denied)
                    return fail(Status::forbidden, "Access denied");
            }
            catch (...)
            {
            }
            return fail(Status::internal_server_error, "Upload failed");
        }

        void require(bool valid)
        {
            if (!valid)
                throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
        }
        auto number(std::string_view value) -> std::uint64_t
        {
            require(!value.empty());
            std::uint64_t n{};
            const auto end = value.data() + value.size();
            const auto result = std::from_chars(value.data(), end, n);
            require(result.ptr == end && result.ec == std::errc{});
            return n;
        }
        void stats(json::object& out, const tx::UploadRecord& r)
        {
            const auto& d = r.delta_;
            if (d.enabled_)
                out["delta"] = json::object{
                    {       "version",                             1},
                    {      "fallback",                   d.fallback_},
                    {  "sourceSha256",            tx::hex(d.digest_)},
                    {"signatureBytes", std::to_string(d.signatures_)},
                    {   "reusedBytes",     std::to_string(d.reused_)},
                    {  "literalBytes",    std::to_string(d.literal_)}
                };
        }
        auto receipt(const tx::UploadRecord& r) -> json::object
        {
            json::object result{
                {     "uploadId",          tx::hex(r.id_)},
                { "bytesWritten", std::to_string(r.size_)},
                {       "sha256",      tx::hex(r.digest_)},
                {"committedAtMs",            r.committed_}
            };
            stats(result, r);
            return result;
        }
        auto describe(const tx::UploadRecord& r) -> json::object
        {
            json::object result{
                {       "uploadId", tx::hex(r.id_)                                   },
                {          "state",                                          r.state_},
                {       "fileSize",                           std::to_string(r.size_)},
                {"committedOffset",                         std::to_string(r.offset_)},
                {    "expiresAtMs",                                        r.expires_},
                {   "prefixSha256",                                tx::hex(r.prefix_)},
                {      "directory",                                      r.directory_},
                {       "fileName",                                           r.name_},
                {     "digestMode", r.expected_.empty() ? "STREAMING" : "PRECOMPUTED"},
                {  "verifiedBytes",
                 std::to_string(r.state_ == "VERIFYING" ? r.verified_ : r.offset_)   }
            };
            stats(result, r);
            if (!r.digest_.empty())
                result["receipt"] = receipt(r);
            return result;
        }
        auto control(core::http::Config& config, std::int64_t owner, std::string_view op,
                     const json::value& body, std::size_t& signatures) -> json::object
        {
            auto& service = *config.uploads_;
            require(body.is_object());
            const auto& data = body.as_object();
            auto field = [&](std::string_view name, bool optional = false) -> std::string
            {
                auto* value = data.if_contains(name);
                if (!value && optional)
                    return {};
                require(value && value->is_string());
                return std::string(value->as_string());
            };
            if (op == "preflight" || op == "inspectPage")
            {
                tx::FileProbe q;
                if (op == "preflight")
                {
                    require(data.size() == 4 && data.at("confirmed").is_bool());
                    q.directory_ = field("directory");
                    q.name_ = field("fileName");
                    q.confirmed_ = data.at("confirmed").as_bool();
                    q.size_ = number(field("fileSize"));
                    q.action_ = "open";
                }
                else
                {
                    require(data.size() == 3);
                    q.id_ = tx::binary(field("preflightId"), 16);
                    q.action_ = field("action");
                    require(q.action_ != "open");
                    auto n = number(field("firstBlock"));
                    require(n <= 65536);
                    q.first_ = static_cast<unsigned>(n);
                }
                auto r = service.inspect(owner, q, config.workers().stopToken());
                json::object result{
                    {"preflightId",           tx::hex(r.id_)},
                    {     "exists",                r.exists_},
                    {      "issue",                 r.issue_},
                    {  "basisSize", std::to_string(r.basis_)},
                    { "signatures",   tx::hex(r.signatures_)}
                };
                if (r.available_)
                    result["availableBytes"] = std::to_string(*r.available_);
                return result;
            }
            if (op == "begin")
            {
                const auto mode = field("digestMode", true);
                require(!data.contains("digestMode") || mode == "STREAMING" ||
                        mode == "PRECOMPUTED");
                const auto* delta = data.if_contains("delta");
                require(!delta || delta->is_bool());
                const auto* confirmed = data.if_contains("confirmed");
                require(!confirmed || confirmed->is_bool());
                require((mode == "PRECOMPUTED") == data.contains("sha256"));
                return describe(service.begin(
                    owner,
                    {tx::binary(field("requestId"), 16), field("directory"), field("fileName"),
                     mode == "PRECOMPUTED" ? tx::binary(field("sha256"), 32) : std::string{},
                     number(field("fileSize")), confirmed && confirmed->as_bool(),
                     delta && delta->as_bool()}));
            }
            if (op == "list")
            {
                const auto* limit = data.if_contains("limit");
                require(!limit ||
                        (limit->is_int64() && limit->as_int64() >= 0 && limit->as_int64() <= 128));
                auto page = service.list(owner, field("state", true),
                                         data.contains("afterId") ? tx::binary(field("afterId"), 16)
                                                                  : std::string{},
                                         limit ? static_cast<unsigned>(limit->as_int64()) : 0);
                json::array list;
                for (const auto& item : page.items_)
                    list.emplace_back(describe(item));
                return {
                    {"uploads",     std::move(list)},
                    { "nextId", tx::hex(page.next_)}
                };
            }
            auto id = tx::binary(field("uploadId"), 16);
            if (op == "signatures")
            {
                auto first = number(field("firstBlock"));
                require(first < 65536);
                auto page = service.signatures(owner, id, static_cast<unsigned>(first),
                                               config.workers().stopToken());
                signatures = page.bytes_.size();
                return {
                    {"firstBlock",      std::to_string(first)},
                    { "basisSize", std::to_string(page.size_)},
                    {"signatures",       tx::hex(page.bytes_)}
                };
            }
            if (op == "status")
                return describe(service.get(owner, id));
            if (op == "abort")
                return describe(service.abort(owner, id));
            require(op == "commit");
            return receipt(service.commit(
                owner, id,
                data.contains("sha256") ? tx::binary(field("sha256"), 32) : std::string{},
                [&]
                {
                    if (config.workers().stopToken().stop_requested())
                        throw work::WorkException(work::WorkError::stopping);
                }));
        }
    } // namespace

    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(deltaDownload)
        {
            http::request_parser<http::string_body> body{std::move(parser)};
            co_await http::async_read(stream, buffer, body, boost::cobalt::use_op);
            extra_data = std::make_pair(body.get()["Netdisk-Delta-Preflight"] == "1",
                                        std::move(body.get().body()));
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }
        NETDISK_CONTROLLER_REQUEST(writeUpload)
        {
            const auto owner = std::any_cast<std::int64_t>(extra_data);
            http::request_parser<http::buffer_body> body{std::move(parser)};
            auto flow =
                service::http::bodyFlow(config.workers(), std::any_cast<std::int64_t>(extra_data),
                                        service::transfer::Direction::receive);
            std::unique_ptr<tx::UploadWriter> writer;
            try
            {
                auto* service = config.uploads_;
                if (!service)
                    throw tx::UploadError(tx::Issue::denied, "Resumable upload disabled");
                auto header = [&](boost::beast::string_view name) -> std::string_view
                {
                    require(body.get().count(name) == 1);
                    return body.get()[name];
                };
                auto id = tx::binary(header("Upload-Id"), 16);
                auto offset = number(header("Upload-Offset"));
                if (body.get().count("Upload-Stream") && body.get()["Upload-Stream"] == "1")
                {
                    if (!service->writers_.try_acquire())
                        throw tx::UploadError(tx::Issue::limit, "Too many uploads");
                    boost::scope::scope_exit release([&] { service->writers_.release(); });
                    auto active_tx = config.workers().trackTransfer();
                    auto stop = config.workers().stopToken();
                    const auto conn_ex = co_await boost::cobalt::this_coro::executor;
                    auto open_fn = [&]
                    { writer = service->open(owner, id, offset, false, {}, false, true); };
                    co_await work::run(config.workers(), work::WorkKind::file, open_fn);
                    static constexpr std::string_view resp_hdr =
                        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                        "Content-Type: application/x-ndjson\r\nConnection: keep-alive\r\n\r\n";
                    co_await boost::asio::async_write(stream, boost::asio::buffer(resp_hdr),
                                                      boost::cobalt::use_op);
                    (void)utils::ssl::swapTlsBuffers(stream, 64UZ * 1024, 0);
                    buffer.reserve(64U * 1024U);
                    auto source = service::http::pacedSource(
                        core::http::fromHttpBody(stream, buffer, body), flow, stop);
                    auto exact = [&](std::span<char> dest) -> boost::cobalt::task<void>
                    {
                        while (!dest.empty())
                        {
                            auto n = co_await source(dest);
                            require(n && n <= dest.size());
                            dest = dest.subspan(n);
                        }
                    };
                    auto send_chunk = [&](std::string_view payload) -> boost::cobalt::task<void>
                    {
                        std::array<char, 32> hbuf{};
                        auto [ptr, ec] = std::to_chars(hbuf.data(), hbuf.data() + hbuf.size(),
                                                       payload.size(), 16);
                        std::string frame;
                        frame.reserve(payload.size() + 24);
                        frame.append(hbuf.data(), static_cast<std::size_t>(ptr - hbuf.data()));
                        frame.append("\r\n");
                        frame.append(payload);
                        frame.append("\r\n");
                        co_await boost::asio::async_write(stream, boost::asio::buffer(frame),
                                                          boost::cobalt::use_op);
                    };
                    struct SItem
                    {
                            int kind_{};
                            std::uint64_t off_{};
                            std::uint64_t len_{};
                            std::string data_;
                    };
                    constexpr std::size_t smax_bytes = 4U * 1024U * 1024U;
                    struct SPipe
                    {
                            std::mutex mu_;
                            std::deque<SItem> q_;
                            std::vector<std::string> pool_;
                            std::size_t bytes_{};
                            std::exception_ptr err_;
                    };
                    auto spipe = std::make_shared<SPipe>();
                    std::optional<boost::cobalt::promise<void>> sactive;
                    auto sdrain = [&](boost::asio::executor_arg_t,
                                      boost::cobalt::executor) -> boost::cobalt::promise<void>
                    {
                        try
                        {
                            while (true)
                            {
                                std::string ack;
                                auto job = [spipe, &writer, stop, &ack]() -> bool
                                {
                                    auto check = [&]
                                    {
                                        if (stop.stop_requested())
                                            throw work::WorkException(work::WorkError::stopping);
                                    };
                                    while (true)
                                    {
                                        SItem item;
                                        {
                                            std::lock_guard lk(spipe->mu_);
                                            if (spipe->q_.empty())
                                                return false;
                                            item = std::move(spipe->q_.front());
                                            if (item.kind_ == 1)
                                                spipe->bytes_ -= item.data_.size();
                                            spipe->q_.pop_front();
                                        }
                                        if (item.kind_ == 1)
                                        {
                                            writer->append(item.off_, item.data_, check,
                                                           tx::stream_chunk_bytes);
                                            std::lock_guard lk(spipe->mu_);
                                            item.data_.clear();
                                            if (spipe->pool_.size() < 4)
                                                spipe->pool_.push_back(std::move(item.data_));
                                        }
                                        else
                                        {
                                            writer->checkpoint(item.off_, item.len_, item.data_,
                                                               true);
                                            ack = json::serialize(describe(writer->finish()));
                                            ack.push_back('\n');
                                            return true;
                                        }
                                    }
                                };
                                bool has_ack =
                                    co_await work::run(config.workers(), work::WorkKind::file, job);
                                if (has_ack)
                                    co_await send_chunk(ack);
                                std::lock_guard lk(spipe->mu_);
                                if (spipe->q_.empty())
                                    break;
                            }
                        }
                        catch (...)
                        {
                            std::lock_guard lk(spipe->mu_);
                            if (!spipe->err_)
                                spipe->err_ = std::current_exception();
                        }
                    };
                    auto sflush = [&]() -> boost::cobalt::task<void>
                    {
                        while (true)
                        {
                            if (sactive)
                            {
                                co_await *sactive;
                                sactive.reset();
                            }
                            std::lock_guard lk(spipe->mu_);
                            if (spipe->err_)
                                std::rethrow_exception(spipe->err_);
                            if (spipe->q_.empty())
                                break;
                            sactive.emplace(sdrain(boost::asio::executor_arg, conn_ex));
                        }
                    };
                    auto push_item = [&](SItem item) -> boost::cobalt::task<void>
                    {
                        std::size_t qbytes{};
                        {
                            std::lock_guard lk(spipe->mu_);
                            if (spipe->err_)
                                std::rethrow_exception(spipe->err_);
                            qbytes = spipe->bytes_;
                        }
                        if (qbytes >= smax_bytes && sactive)
                        {
                            co_await *sactive;
                            sactive.reset();
                            std::lock_guard lk(spipe->mu_);
                            if (spipe->err_)
                                std::rethrow_exception(spipe->err_);
                        }
                        bool need = false;
                        {
                            std::lock_guard lk(spipe->mu_);
                            if (item.kind_ == 1)
                                spipe->bytes_ += item.data_.size();
                            spipe->q_.push_back(std::move(item));
                            need = !sactive.has_value();
                        }
                        if (sactive && sactive->ready())
                        {
                            co_await *sactive;
                            sactive.reset();
                            std::lock_guard lk(spipe->mu_);
                            if (spipe->err_)
                                std::rethrow_exception(spipe->err_);
                            need = !spipe->q_.empty();
                        }
                        if (need)
                            sactive.emplace(sdrain(boost::asio::executor_arg, conn_ex));
                    };
                    auto read_u64 = [](const char* p) -> std::uint64_t
                    {
                        std::uint64_t v{};
                        for (int i = 0; i < 8; ++i)
                            v |= std::uint64_t(static_cast<unsigned char>(p[i])) << (i * 8);
                        return v;
                    };
                    std::exception_ptr serr;
                    try
                    {
                        while (true)
                        {
                            std::array<char, 16> hdr{};
                            co_await exact(hdr);
                            const auto poff = read_u64(hdr.data());
                            const auto plen = read_u64(hdr.data() + 8);
                            if (plen == 0)
                                break;
                            require(plen <= tx::checkpoint_bytes);
                            std::string pdig(32, '\0');
                            co_await exact(pdig);
                            std::uint64_t pused = 0;
                            while (pused < plen)
                            {
                                std::string buf;
                                {
                                    std::lock_guard lk(spipe->mu_);
                                    if (!spipe->pool_.empty())
                                    {
                                        buf = std::move(spipe->pool_.back());
                                        spipe->pool_.pop_back();
                                    }
                                }
                                const auto want = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(tx::stream_chunk_bytes, plen - pused));
                                buf.resize(want);
                                std::size_t got = 0;
                                while (got < want)
                                {
                                    auto n = co_await source(
                                        std::span<char>(buf.data() + got, want - got));
                                    require(n && n <= want - got);
                                    got += n;
                                }
                                co_await push_item(SItem{1, poff + pused, want, std::move(buf)});
                                pused += want;
                            }
                            co_await push_item(SItem{2, poff, plen, std::move(pdig)});
                        }
                        std::array<char, 1> eof_buf{};
                        require((co_await source(eof_buf)) == 0);
                        require(body.is_done());
                        co_await sflush();
                        static constexpr std::string_view term = "0\r\n\r\n";
                        co_await boost::asio::async_write(stream, boost::asio::buffer(term),
                                                          boost::cobalt::use_op);
                        extra_data = StreamDone{};
                        auto cleanup = [&] { writer.reset(); };
                        co_await work::run(config.workers(), work::WorkKind::file, cleanup);
                        body.get().body() = {};
                        co_return pro::make_proxy<core::http::proxy::Request>(
                            std::move(body.get()));
                    }
                    catch (...)
                    {
                        serr = std::current_exception();
                    }
                    try
                    {
                        co_await sflush();
                    }
                    catch (...)
                    {
                    }
                    if (writer)
                    {
                        auto cleanup = [&] { writer.reset(); };
                        co_await work::run(config.workers(), work::WorkKind::file, cleanup);
                    }
                    body.get().keep_alive(false);
                    std::rethrow_exception(serr);
                }
                const bool prefix_digest = body.get().count("Upload-Prefix-SHA256") != 0;
                if (prefix_digest)
                    require(body.get().count("Upload-Part-SHA256") == 0);
                auto digest = tx::binary(
                    header(prefix_digest ? "Upload-Prefix-SHA256" : "Upload-Part-SHA256"), 32);
                const bool delta =
                    body.get().target().starts_with("/service/file/uploads/delta/write");
                std::string sourceDigest;
                bool fallback = false;
                if (delta)
                {
                    auto mode = header("Upload-Delta-Mode");
                    require(mode == "copy" || mode == "literal");
                    fallback = mode == "literal";
                    if (!fallback)
                        sourceDigest = tx::binary(header("Upload-Source-SHA256"), 32);
                    require(body.content_length() &&
                            *body.content_length() <= tx::checkpoint_bytes + 65536);
                }
                auto length = body.content_length();
                if (delta)
                    length = number(header("Upload-Part-Length"));
                else if (!length || body.get().count("Upload-Part-Length"))
                {
                    auto declared = number(header("Upload-Part-Length"));
                    require(!length || declared == *length);
                    length = declared;
                }
                require(*length && *length <= tx::checkpoint_bytes);
                if (!service->writers_.try_acquire())
                    throw tx::UploadError(tx::Issue::limit, "Too many uploads");
                boost::scope::scope_exit release([&] { service->writers_.release(); });
                auto active = config.workers().trackTransfer();
                auto open = [&]
                {
                    writer = service->open(owner, id, offset, delta, sourceDigest, fallback,
                                           prefix_digest);
                };
                co_await work::run(config.workers(), work::WorkKind::file, open);
                if (utils::string::iequalsAscii(body.get()[http::field::expect], "100-continue"))
                {
                    http::response<http::empty_body> interim{Status::continue_,
                                                             body.get().version()};
                    co_await http::async_write(stream, interim, boost::cobalt::use_op);
                }
                buffer.reserve(64U * 1024U);
                auto source =
                    service::http::pacedSource(core::http::fromHttpBody(stream, buffer, body), flow,
                                               config.workers().stopToken());
                auto storage = std::make_unique_for_overwrite<char[]>(tx::chunk_bytes);
                std::span<char> block(storage.get(), tx::chunk_bytes);
                std::uint64_t used{};
                std::size_t filled = 0;
                // One request carries precisely one part. Drain the parser before checkpointing.
                if (delta)
                {
                    // Each record has a big-endian basis offset (all bits set for literals)
                    // and a length. The output offset advances contiguously.
                    auto exact = [&](std::span<char> dest) -> boost::cobalt::task<void>
                    {
                        while (!dest.empty())
                        {
                            auto n = co_await source(dest);
                            require(n && n <= dest.size());
                            dest = dest.subspan(n);
                        }
                    };
                    auto check = [&]
                    {
                        if (config.workers().stopToken().stop_requested())
                            throw work::WorkException(work::WorkError::stopping);
                    };
                    unsigned records{};
                    while (used < *length)
                    {
                        require(++records <= 4096);
                        co_await exact(block.first(16));
                        auto integer = [&](unsigned pos)
                        {
                            std::uint64_t val{};
                            for (unsigned j = 0; j < 8; ++j)
                                val = (val << 8) | static_cast<unsigned char>(block[pos + j]);
                            return val;
                        };
                        auto from = integer(0), n = integer(8);
                        require(n && n <= *length - used);
                        if (from == UINT64_MAX)
                        {
                            require(n <= block.size());
                            co_await exact(block.first(n));
                        }
                        auto apply = [&]
                        {
                            check();
                            if (from == UINT64_MAX)
                                writer->append(offset + used, {block.data(), n}, check);
                            else
                                writer->copy(offset + used, from, n, check);
                        };
                        co_await work::run(config.workers(), work::WorkKind::file, apply);
                        used += n;
                    }
                    require((co_await source(block)) == 0);
                }
                else
                {
                    constexpr std::size_t max_slots = 16;
                    struct PipeState
                    {
                            std::mutex mu_;
                            std::deque<std::pair<std::uint64_t, std::string>> q_;
                            std::vector<std::string> pool_;
                            std::exception_ptr err_;
                    };
                    auto pipe = std::make_shared<PipeState>();
                    std::optional<boost::cobalt::promise<void>> active;
                    auto stop = config.workers().stopToken();
                    const auto conn_ex = co_await boost::cobalt::this_coro::executor;
                    auto drain = [&](boost::asio::executor_arg_t,
                                     boost::cobalt::executor) -> boost::cobalt::promise<void>
                    {
                        auto job = [pipe, &writer, stop]()
                        {
                            auto check = [&]
                            {
                                if (stop.stop_requested())
                                    throw work::WorkException(work::WorkError::stopping);
                            };
                            while (true)
                            {
                                std::pair<std::uint64_t, std::string> item;
                                {
                                    std::lock_guard lk(pipe->mu_);
                                    if (pipe->q_.empty())
                                        return;
                                    item = std::move(pipe->q_.front());
                                    pipe->q_.pop_front();
                                }
                                writer->append(item.first, item.second, check);
                                std::lock_guard lk(pipe->mu_);
                                item.second.clear();
                                if (pipe->pool_.size() < max_slots)
                                    pipe->pool_.push_back(std::move(item.second));
                            }
                        };
                        try
                        {
                            co_await work::run(config.workers(), work::WorkKind::file, job);
                        }
                        catch (...)
                        {
                            std::lock_guard lk(pipe->mu_);
                            if (!pipe->err_)
                                pipe->err_ = std::current_exception();
                        }
                    };
                    auto flush_pipe = [&]() -> boost::cobalt::task<void>
                    {
                        while (true)
                        {
                            if (active)
                            {
                                co_await *active;
                                active.reset();
                            }
                            std::lock_guard lk(pipe->mu_);
                            if (pipe->err_)
                                std::rethrow_exception(pipe->err_);
                            if (pipe->q_.empty())
                                break;
                            active.emplace(drain(boost::asio::executor_arg, conn_ex));
                        }
                    };
                    std::string cur;
                    cur.resize(tx::chunk_bytes);
                    std::exception_ptr loop_err;
                    try
                    {
                        while (const auto n = co_await source(
                                   std::span<char>(cur.data() + filled, cur.size() - filled)))
                        {
                            require(n <= *length - used - filled);
                            filled += n;
                            if (filled < cur.size() && used + filled < *length)
                                continue;
                            cur.resize(filled);
                            std::size_t qsz{};
                            {
                                std::lock_guard lk(pipe->mu_);
                                if (pipe->err_)
                                    std::rethrow_exception(pipe->err_);
                                qsz = pipe->q_.size();
                            }
                            if (qsz >= max_slots && active)
                            {
                                co_await *active;
                                active.reset();
                                std::lock_guard lk(pipe->mu_);
                                if (pipe->err_)
                                    std::rethrow_exception(pipe->err_);
                            }
                            bool need_spawn = false;
                            std::string next_buf;
                            {
                                std::lock_guard lk(pipe->mu_);
                                pipe->q_.emplace_back(offset + used, std::move(cur));
                                need_spawn = !active.has_value();
                                if (!pipe->pool_.empty())
                                {
                                    next_buf = std::move(pipe->pool_.back());
                                    pipe->pool_.pop_back();
                                }
                            }
                            if (active && active->ready())
                            {
                                co_await *active;
                                active.reset();
                                std::lock_guard lk(pipe->mu_);
                                if (pipe->err_)
                                    std::rethrow_exception(pipe->err_);
                                need_spawn = !pipe->q_.empty();
                            }
                            if (need_spawn)
                                active.emplace(drain(boost::asio::executor_arg, conn_ex));
                            used += filled;
                            filled = 0;
                            cur = std::move(next_buf);
                            cur.resize(tx::chunk_bytes);
                        }
                        co_await flush_pipe();
                    }
                    catch (...)
                    {
                        loop_err = std::current_exception();
                    }
                    if (loop_err)
                    {
                        try
                        {
                            co_await flush_pipe();
                        }
                        catch (...)
                        {
                        }
                        std::rethrow_exception(loop_err);
                    }
                }
                require(body.is_done() && used == *length);
                auto finish = [&]
                {
                    writer->checkpoint(offset, used, digest, prefix_digest);
                    auto result = describe(writer->finish());
                    writer.reset();
                    return json::serialize(result);
                };
                auto result = co_await work::run(config.workers(), work::WorkKind::file, finish);
                extra_data = Reply{Status::ok, std::move(result)};
            }
            catch (...)
            {
                extra_data = failure();
                if (!body.is_done())
                    body.get().keep_alive(false);
            }
            if (writer)
            {
                auto cleanup = [&] { writer.reset(); };
                co_await work::run(config.workers(), work::WorkKind::file, cleanup);
            }
            body.get().body() = {};
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(body.get()));
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(deltaDownload)
        {
            Reply reply;
            try
            {
                auto active = config.workers().trackTransfer();
                boost::asio::random_access_file file(co_await boost::cobalt::this_coro::executor);
                std::size_t signatures{}, instructions{};
                auto invoke = [&]
                {
                    namespace delta = service::http::delta;
                    const auto& [preview, input] =
                        std::any_cast<const std::pair<bool, std::string>&>(extra_data);
                    auto query = delta::query(input);
                    auto result = tx::planDownload(file, query, config.workers().stopToken());
                    if (!preview)
                    {
                        signatures = query.signatures_.size();
                        instructions = result.instructions_.size();
                    }
                    std::string out;
                    if (preview)
                    {
                        delta::append(out, result.scanned_);
                        delta::append(out, result.reason_.size());
                        out += result.reason_;
                    }
                    return out + delta::encode(result);
                };
                reply.body_ = co_await work::run(config.workers(), work::WorkKind::file, invoke);
                if (auto& resources = config.workers().transfers_)
                {
                    if (signatures)
                        co_await resources->charge(connection.user_id_, tx::Direction::receive,
                                                   signatures, config.workers().stopToken());
                    if (instructions)
                        co_await resources->charge(connection.user_id_, tx::Direction::send,
                                                   instructions, config.workers().stopToken());
                }
                reply.status_ = Status::ok;
            }
            catch (const std::invalid_argument&)
            {
                reply = fail(Status::bad_request, "Invalid file plan");
            }
            catch (...)
            {
                reply = failure();
            }
            co_await connection.staticBodyReply(
                reply.status_, reply.body_, reply.body_.size(),
                reply.status_ == Status::ok ? "application/octet-stream" : "application/json",
                config);
        }
        NETDISK_CONTROLLER_RESPONSE(resumableUpload)
        {
            if (std::any_cast<StreamDone>(&extra_data))
                co_return;
            Reply reply;
            if (const auto* result = std::any_cast<Reply>(&extra_data))
                reply = *result;
            else if (!config.uploads_)
                reply = fail(Status::forbidden, "Resumable upload disabled");
            else
                try
                {
                    const auto& body = std::any_cast<const json::value&>(extra_data);
                    auto url =
                        boost::urls::parse_relative_ref(connection.getRequestProxy()->target())
                            .value();
                    const auto action =
                        url.path() == "/service/file/uploads/delta/preflight/signatures"
                            ? std::string("inspectPage")
                            : std::string(url.segments().back());
                    std::size_t signatures{};
                    auto invoke = [&]
                    {
                        return json::serialize(
                            control(config, connection.user_id_, action, body, signatures));
                    };
                    reply.body_ =
                        co_await work::run(config.workers(), work::WorkKind::file, invoke);
                    if (signatures && config.workers().transfers_)
                        co_await config.workers().transfers_->charge(
                            connection.user_id_, tx::Direction::send, signatures,
                            config.workers().stopToken());
                    reply.status_ = Status::ok;
                }
                catch (...)
                {
                    reply = failure();
                }
            co_await connection.staticBodyReply(reply.status_, reply.body_, reply.body_.size(),
                                                "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
