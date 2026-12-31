#include "netdisk-cpp/controller/http/UploadParser.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/http3/Server.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/data/User.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/write.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

#include <proxy/v4/proxy.h>

namespace netdisk::controller::http3::detail
{
    namespace
    {
        namespace tx = service::transfer;
        namespace work = core::work;
        namespace wire = boost::beast::http;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        namespace fs = std::filesystem;

        struct Reply
        {
                unsigned status_{400U};
                std::string body_;
        };

        auto failJson(unsigned status, std::string_view message) -> Reply
        {
            return {
                status, json::serialize(json::object{{"error", message}}
                 )
            };
        }

        void requireUpload(bool ok)
        {
            if (!ok)
                throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
        }

        auto parseU64(std::string_view value) -> std::uint64_t
        {
            const auto parsed = utils::string::parseUint64(value);
            requireUpload(parsed.has_value());
            return *parsed;
        }

        auto makeHeaderView(const core::http3::Request& req, wire::verb method)
            -> wire::request<wire::empty_body>
        {
            wire::request<wire::empty_body> beast_req(method, req.target_, 11);
            if (!req.authority_.empty() && req.headerCount("host") == 0UZ)
                beast_req.set(wire::field::host, req.authority_);
            for (const auto& [k, v] : req.headers_)
                beast_req.insert(k, v);
            return beast_req;
        }

        auto describeArchiveReceipt(const tx::ArchiveReceipt& r) -> json::object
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

        auto mapArchiveFailure() -> Reply
        {
            try
            {
                throw;
            }
            catch (const tx::PartialPublication& e)
            {
                return {
                    500U, json::serialize(json::object{
                                                       {"state", "PARTIAL"}, {"published", std::to_string(e.published_)}}
                     )
                };
            }
            catch (const tx::UploadError& e)
            {
                using enum tx::Issue;
                switch (e.issue_)
                {
                case missing:
                    return failJson(404U, e.what());
                case invalid:
                    return failJson(400U, e.what());
                case exists:
                case conflict:
                    return failJson(409U, e.what());
                case denied:
                    return failJson(403U, e.what());
                case limit:
                    return failJson(413U, e.what());
                case digest:
                    return failJson(422U, e.what());
                default:
                    break;
                }
            }
            catch (const std::invalid_argument&)
            {
                return failJson(400U, "Invalid archive request");
            }
            catch (const work::WorkException&)
            {
                return failJson(503U, "Archive worker unavailable");
            }
            catch (const boost::system::system_error&)
            {
                return failJson(400U, "Incomplete archive request");
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::no_space_on_device)
                    return failJson(507U, "Insufficient storage");
                if (e.code() == std::errc::permission_denied ||
                    e.code() == std::errc::operation_not_permitted)
                    return failJson(403U, "Permission denied");
            }
            catch (...)
            {
            }
            return failJson(500U, "Archive upload failed");
        }

        void describeDelta(json::object& out, const tx::UploadRecord& r)
        {
            const auto& d = r.delta_;
            if (d.enabled_)
            {
                out["delta"] = json::object{
                    {       "version",                             1},
                    {      "fallback",                   d.fallback_},
                    {  "sourceSha256",            tx::hex(d.digest_)},
                    {"signatureBytes", std::to_string(d.signatures_)},
                    {   "reusedBytes",     std::to_string(d.reused_)},
                    {  "literalBytes",    std::to_string(d.literal_)}
                };
            }
        }

        auto describeUploadRecord(const tx::UploadRecord& r) -> json::object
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
            describeDelta(result, r);
            if (!r.digest_.empty())
            {
                json::object rec{
                    {     "uploadId",          tx::hex(r.id_)},
                    { "bytesWritten", std::to_string(r.size_)},
                    {       "sha256",      tx::hex(r.digest_)},
                    {"committedAtMs",            r.committed_}
                };
                describeDelta(rec, r);
                result["receipt"] = std::move(rec);
            }
            return result;
        }

        auto mapUploadFailure() -> Reply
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
                    return failJson(410U, e.what());
                case denied:
                    return failJson(403U, e.what());
                case invalid:
                    return failJson(400U, e.what());
                case digest:
                    return failJson(422U, e.what());
                case missing:
                    return failJson(404U, e.what());
                case limit:
                    return failJson(429U, e.what());
                case conflict:
                case uncertain:
                case exists:
                case busy:
                    return failJson(409U, e.what());
                }
            }
            catch (const work::WorkException&)
            {
                return failJson(503U, "File service unavailable");
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::permission_denied)
                    return failJson(403U, "Access denied");
            }
            catch (...)
            {
            }
            return failJson(500U, "Upload failed");
        }

        auto h3BodySource(core::http3::ResponseStream& response, tx::TransferFlow flow,
                          std::stop_token stop) -> core::http::StreamSource
        {
            return [&response, flow = std::move(flow),
                    stop](std::span<char> out) mutable -> cobalt::task<std::size_t>
            {
                if (!flow.limited())
                    co_return co_await response.readBody(out, stop);
                auto grant = co_await flow.acquire(out.size(), stop);
                const std::size_t n = co_await response.readBody(out.first(grant.size()), stop);
                grant.commit(n);
                co_return n;
            };
        }

        struct H3ArchiveSource
        {
                core::http3::ResponseStream& response_;
                const core::http3::Request& req_;
                tx::TransferFlow flow_;
                std::stop_token stop_;

                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    if (req_.headerCount("expect") != 0UZ)
                        (void)response_.sendInterim(100U);
                    constexpr std::size_t kCap = 256UZ * 1024UZ;
                    std::vector<char> block(kCap);
                    std::size_t filled = 0UZ;
                    auto flush = [&]() -> cobalt::task<bool>
                    {
                        if (filled == 0UZ)
                            co_return true;
                        const bool ok = co_await receiver.append(receiver.received(),
                                                                 std::span(block).first(filled));
                        filled = 0UZ;
                        co_return ok;
                    };
                    while (true)
                    {
                        if (stop_.stop_requested())
                            throw std::runtime_error("Archive stopped");
                        std::span<char> dst(block.data() + filled, kCap - filled);
                        std::size_t got = 0UZ;
                        if (flow_.limited())
                        {
                            auto grant = co_await flow_.acquire(dst.size(), stop_);
                            got = co_await response_.readBody(dst.first(grant.size()), stop_);
                            grant.commit(got);
                        }
                        else
                        {
                            got = co_await response_.readBody(dst, stop_);
                        }
                        if (got == 0UZ)
                            break;
                        filled += got;
                        if (filled == kCap && !co_await flush())
                            co_return std::string{};
                    }
                    if (!co_await flush())
                        co_return std::string{};
                    std::size_t digest_count = 0UZ;
                    std::string_view digest_value;
                    for (const auto& [k, v] : response_.bodyTrailers())
                    {
                        if (k == "content-digest")
                        {
                            ++digest_count;
                            digest_value = v;
                        }
                    }
                    if (!response_.bodyEof() || digest_count != 1UZ)
                        throw tx::UploadError(tx::Issue::invalid, "Missing Content-Digest trailer");
                    co_return service::http::parseDigest(digest_value);
                }
        };
    } // namespace

    auto handleUpload(core::http3::ResponseStream& response, const core::http3::Request& req,
                      const boost::urls::matches&, core::http::Config& config, std::uint64_t)
        -> cobalt::task<void>
    {
        if (req.headerCount("transfer-encoding") != 0UZ)
        {
            response.errorReply(400U, "Transfer-Encoding forbidden on HTTP/3");
            co_return;
        }
        service::http::UploadOptions options;
        try
        {
            options = http::detail::parseUploadInfo(req.header("info"));
        }
        catch (...)
        {
            response.errorReply(400U, "Invalid upload info");
            co_return;
        }
        if (const auto cl = req.header("content-length"); !cl.empty())
        {
            const auto parsed = utils::string::parseUint64(cl);
            if (!parsed || *parsed != options.size_)
            {
                response.errorReply(400U, "Content-Length mismatch");
                co_return;
            }
        }
        auto flow =
            service::http::bodyFlow(config.workers(), response.user_id_, tx::Direction::receive);
        const auto active = config.workers().trackTransfer();
        const auto executor = co_await cobalt::this_coro::executor;
        const auto stop = config.workers().stopToken();
        std::optional<utils::filesystem::TemporaryUpload> temporary;
        auto open = [&]
        {
            if (utils::filesystem::reservedUploadPath(options.target_))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
            if (options.confirmed_ || !fs::is_regular_file(options.target_))
                temporary.emplace(options.target_.parent_path(), executor);
        };
        try
        {
            co_await work::run(config.workers(), work::WorkKind::file, open, stop,
                               work::WorkPolicy::admitted_transfer);
        }
        catch (const std::system_error& e)
        {
            response.errorReply(e.code() == std::errc::permission_denied ? 403U : 500U,
                                "Cannot stage upload");
            co_return;
        }
        if (utils::string::iequalsAscii(req.header("expect"), "100-continue"))
            (void)response.sendInterim(100U);

        std::exception_ptr failure;
        try
        {
            const std::size_t buf_cap = flow.limited() ? 256UZ * 1024UZ : 1024UZ * 1024UZ;
            std::vector<char> buf(buf_cap);
            std::uint64_t received = 0ULL;
            while (true)
            {
                std::size_t n = 0UZ;
                if (flow.limited())
                {
                    auto grant = co_await flow.acquire(buf.size(), stop);
                    n = co_await response.readBody(std::span(buf).first(grant.size()), stop);
                    grant.commit(n);
                }
                else
                {
                    n = co_await response.readBody(buf, stop);
                }
                if (n == 0UZ)
                    break;
                if (received + n > options.size_)
                    throw tx::UploadError(tx::Issue::limit, "Upload body exceeds declared size");
                if (temporary)
                    co_await boost::asio::async_write(
                        temporary->file(), boost::asio::buffer(buf.data(), n), cobalt::use_op);
                received += n;
            }
            if (received != options.size_)
                throw tx::UploadError(tx::Issue::invalid, "Incomplete upload body");
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        bool stored = false;
        if (temporary)
        {
            auto finish = [&]
            {
                const boost::scope::scope_exit cleanup([&] { temporary.reset(); });
                if (!failure && !stop.stop_requested())
                    stored = temporary->publish(options.target_, options.confirmed_);
            };
            co_await work::run(config.workers(), work::WorkKind::file, finish, {},
                               work::WorkPolicy::admitted_transfer);
        }
        if (failure)
        {
            try
            {
                std::rethrow_exception(failure);
            }
            catch (const tx::UploadError& e)
            {
                response.errorReply(e.issue_ == tx::Issue::limit ? 413U : 400U, e.what());
                co_return;
            }
            catch (...)
            {
                response.errorReply(500U, "Upload failed");
                co_return;
            }
        }
        if (stop.stop_requested())
        {
            response.errorReply(503U, "Server stopping");
            co_return;
        }
        const std::string_view body = stored ? "true" : "false";
        response.sendStaticBody(200U, "application/json", body);
    }

    auto handleUploadArchive(core::http3::ResponseStream& response, const core::http3::Request& req,
                             const boost::urls::matches&, core::http::Config& config, std::uint64_t)
        -> cobalt::task<void>
    {
        auto flow =
            service::http::bodyFlow(config.workers(), response.user_id_, tx::Direction::receive);
        Reply reply;
        try
        {
            const auto header_view = makeHeaderView(req, wire::verb::post);
            auto header = http::detail::parseArchiveUploadHeader(header_view, false, config.tasks_,
                                                                 response.user_id_, /*http3=*/true);
            if (header.links_ != utils::compression::ArchiveLinks::off &&
                (!config.tasks_ || !config.tasks_->allow_archive_links_))
                throw tx::UploadError(tx::Issue::denied, "Link restoration disabled");
            header.owner_ = response.user_id_;
            if (config.tasks_)
                header.receipts_ = &config.tasks_->receipts_;
            H3ArchiveSource source{response, req, std::move(flow), config.workers().stopToken()};
            const auto result = co_await tx::receiveArchive(
                config.workers(), header, pro::make_proxy_view<tx::ArchiveUploadSource>(source),
                config.workers().stopToken());
            auto doc = describeArchiveReceipt(result);
            if (header.receipt_id_)
                doc["receiptId"] = tx::hex(*header.receipt_id_);
            reply = {200U, json::serialize(doc)};
        }
        catch (...)
        {
            reply = mapArchiveFailure();
        }
        response.sendStaticBody(reply.status_, "application/json", reply.body_);
    }

    auto handleBatchUploadFiles(std::shared_ptr<service::http::BatchUploadReceipts> receipts,
                                core::http3::ResponseStream& response,
                                const core::http3::Request& req, const boost::urls::matches&,
                                core::http::Config& config, std::uint64_t) -> cobalt::task<void>
    {
        if (req.headerCount("transfer-encoding") != 0UZ)
        {
            response.errorReply(400U, "Transfer-Encoding forbidden on HTTP/3");
            co_return;
        }
        std::filesystem::path destination;
        std::string method(req.header("method"));
        try
        {
            destination =
                http::detail::decodeUploadPath(std::string(req.header("targetpath")), true);
            if (utils::compression::findProfile(method, {}) == nullptr)
                http::detail::invalidUploadInfo();
        }
        catch (...)
        {
            response.errorReply(400U, "Invalid batch upload parameters");
            co_return;
        }
        auto flow =
            service::http::bodyFlow(config.workers(), response.user_id_, tx::Direction::receive);
        auto permit = co_await config.workers().acquire(work::WorkKind::stream_input);
        if (utils::string::iequalsAscii(req.header("expect"), "100-continue"))
            (void)response.sendInterim(100U);
        utils::compression::FileStarted file_started;
        const auto remote_hdr = req.header("remoteid");
        if (!remote_hdr.empty() && receipts)
        {
            service::http::BatchUploadReceipts::Id session_id{};
            const auto* end = remote_hdr.data() + remote_hdr.size();
            const auto parsed = std::from_chars(remote_hdr.data(), end, session_id);
            if (parsed.ec == std::errc{} && parsed.ptr == end && session_id > 0)
            {
                auto beast_req = makeHeaderView(req, wire::verb::post);
                auto view = pro::make_proxy_view<core::http::proxy::Request>(beast_req);
                std::int64_t owner = data::User::invalid_id_;
                if (http::security::verifyUserToken(view, config, owner) &&
                    owner != data::User::invalid_id_)
                    file_started = co_await receipts->fileStarted(owner, session_id);
            }
        }
        const auto status = co_await service::http::receiveBatchArchive(
            h3BodySource(response, std::move(flow), config.workers().stopToken()),
            std::move(destination), std::move(method), permit, std::move(file_started),
            {.stop_ = config.workers().stopToken()});
        if (status != wire::status::ok)
        {
            response.errorReply(static_cast<unsigned>(status), wire::obsolete_reason(status));
            co_return;
        }
        response.sendStaticBody(200U, "application/octet-stream", {});
    }

    auto handleWriteUpload(core::http3::ResponseStream& response, const core::http3::Request& req,
                           const boost::urls::matches&, core::http::Config& config, std::uint64_t)
        -> cobalt::task<void>
    {
        if (req.headerCount("transfer-encoding") != 0UZ)
        {
            response.errorReply(400U, "Transfer-Encoding forbidden on HTTP/3");
            co_return;
        }
        auto flow =
            service::http::bodyFlow(config.workers(), response.user_id_, tx::Direction::receive);
        std::unique_ptr<tx::UploadWriter> writer;
        const auto owner = response.user_id_;
        std::optional<Reply> error_reply;
        try
        {
            auto* service = config.uploads_;
            if (!service)
                throw tx::UploadError(tx::Issue::denied, "Resumable upload disabled");
            auto header = [&](std::string_view lower_name) -> std::string_view
            {
                requireUpload(req.headerCount(lower_name) == 1UZ);
                return req.header(lower_name);
            };
            auto id = tx::binary(header("upload-id"), 16);
            auto offset = parseU64(header("upload-offset"));
            if (req.header("upload-stream") == "1")
            {
                if (!service->writers_.try_acquire())
                    throw tx::UploadError(tx::Issue::limit, "Too many uploads");
                boost::scope::scope_exit release([&] { service->writers_.release(); });
                auto active_tx = config.workers().trackTransfer();
                auto stop = config.workers().stopToken();
                const auto conn_ex = co_await cobalt::this_coro::executor;
                auto open_fn = [&]
                { writer = service->open(owner, id, offset, false, {}, false, true); };
                co_await work::run(config.workers(), work::WorkKind::file, open_fn);
                if (!response.openStreamResponse(200U, "application/x-ndjson"))
                    throw std::runtime_error("Failed to open HTTP/3 NDJSON stream");
                auto source = h3BodySource(response, std::move(flow), stop);
                auto exact = [&](std::span<char> dest) -> cobalt::task<void>
                {
                    while (!dest.empty())
                    {
                        const auto n = co_await source(dest);
                        requireUpload(n != 0UZ && n <= dest.size());
                        dest = dest.subspan(n);
                    }
                };
                struct SItem
                {
                        int kind_{};
                        std::uint64_t off_{};
                        std::uint64_t len_{};
                        std::string data_;
                };
                constexpr std::size_t smax_bytes = 4UZ * 1024UZ * 1024UZ;
                struct SPipe
                {
                        std::mutex mu_;
                        std::deque<SItem> q_;
                        std::vector<std::string> pool_;
                        std::size_t bytes_{};
                        std::exception_ptr err_;
                };
                auto spipe = std::make_shared<SPipe>();
                std::optional<cobalt::promise<void>> sactive;
                auto sdrain = [&](boost::asio::executor_arg_t,
                                  cobalt::executor) -> cobalt::promise<void>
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
                                        writer->checkpoint(item.off_, item.len_, item.data_, true);
                                        ack =
                                            json::serialize(describeUploadRecord(writer->finish()));
                                        ack.push_back('\n');
                                        return true;
                                    }
                                }
                            };
                            const bool has_ack =
                                co_await work::run(config.workers(), work::WorkKind::file, job);
                            if (has_ack)
                                co_await response.writeStreamData(ack, false, stop);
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
                auto sflush = [&]() -> cobalt::task<void>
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
                auto push_item = [&](SItem item) -> cobalt::task<void>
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
                        requireUpload(plen <= tx::checkpoint_bytes);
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
                            std::size_t got = 0UZ;
                            while (got < want)
                            {
                                const auto n =
                                    co_await source(std::span<char>(buf.data() + got, want - got));
                                requireUpload(n != 0UZ && n <= want - got);
                                got += n;
                            }
                            co_await push_item(SItem{1, poff + pused, want, std::move(buf)});
                            pused += want;
                        }
                        co_await push_item(SItem{2, poff, plen, std::move(pdig)});
                    }
                    std::array<char, 1> eof_buf{};
                    requireUpload((co_await source(eof_buf)) == 0UZ);
                    co_await sflush();
                    co_await response.writeStreamData({}, true, stop);
                    response.finishStreamResponse();
                    auto cleanup = [&] { writer.reset(); };
                    co_await work::run(config.workers(), work::WorkKind::file, cleanup);
                    co_return;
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
                response.finishStreamResponse();
                std::rethrow_exception(serr);
            }

            const bool prefix_digest = req.headerCount("upload-prefix-sha256") != 0UZ;
            if (prefix_digest)
                requireUpload(req.headerCount("upload-part-sha256") == 0UZ);
            auto digest = tx::binary(
                header(prefix_digest ? "upload-prefix-sha256" : "upload-part-sha256"), 32);
            const bool delta = req.target_.starts_with("/service/file/uploads/delta/write");
            std::string source_digest;
            bool fallback = false;
            std::optional<std::uint64_t> length;
            if (const auto cl = req.header("content-length"); !cl.empty())
                length = parseU64(cl);
            if (delta)
            {
                auto mode = header("upload-delta-mode");
                requireUpload(mode == "copy" || mode == "literal");
                fallback = mode == "literal";
                if (!fallback)
                    source_digest = tx::binary(header("upload-source-sha256"), 32);
                requireUpload(!length || *length <= tx::checkpoint_bytes + 65536ULL);
                length = parseU64(header("upload-part-length"));
            }
            else if (!length || req.headerCount("upload-part-length") != 0UZ)
            {
                auto declared = parseU64(header("upload-part-length"));
                requireUpload(!length || declared == *length);
                length = declared;
            }
            requireUpload(*length != 0ULL && *length <= tx::checkpoint_bytes);
            if (!service->writers_.try_acquire())
                throw tx::UploadError(tx::Issue::limit, "Too many uploads");
            boost::scope::scope_exit release([&] { service->writers_.release(); });
            auto active = config.workers().trackTransfer();
            auto open = [&]
            {
                writer =
                    service->open(owner, id, offset, delta, source_digest, fallback, prefix_digest);
            };
            co_await work::run(config.workers(), work::WorkKind::file, open);
            if (utils::string::iequalsAscii(req.header("expect"), "100-continue"))
                (void)response.sendInterim(100U);
            auto source = h3BodySource(response, std::move(flow), config.workers().stopToken());
            auto storage = std::make_unique_for_overwrite<char[]>(tx::chunk_bytes);
            std::span<char> block(storage.get(), tx::chunk_bytes);
            std::uint64_t used = 0ULL;
            if (delta)
            {
                auto exact = [&](std::span<char> dest) -> cobalt::task<void>
                {
                    while (!dest.empty())
                    {
                        const auto n = co_await source(dest);
                        requireUpload(n != 0UZ && n <= dest.size());
                        dest = dest.subspan(n);
                    }
                };
                auto check = [&]
                {
                    if (config.workers().stopToken().stop_requested())
                        throw work::WorkException(work::WorkError::stopping);
                };
                unsigned records = 0U;
                while (used < *length)
                {
                    requireUpload(++records <= 4096U);
                    co_await exact(block.first(16));
                    auto integer = [&](unsigned pos)
                    {
                        std::uint64_t val{};
                        for (unsigned j = 0; j < 8; ++j)
                            val = (val << 8) | static_cast<unsigned char>(block[pos + j]);
                        return val;
                    };
                    const auto from = integer(0);
                    const auto n = integer(8);
                    requireUpload(n != 0ULL && n <= *length - used);
                    if (from == UINT64_MAX)
                    {
                        requireUpload(n <= block.size());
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
                requireUpload((co_await source(block)) == 0UZ);
            }
            else
            {
                std::size_t filled = 0UZ;
                while (const auto n = co_await source(block.subspan(filled)))
                {
                    requireUpload(n <= *length - used - filled);
                    filled += n;
                    if (filled < block.size() && used + filled < *length)
                        continue;
                    auto append = [&]
                    {
                        auto check = [&]
                        {
                            if (config.workers().stopToken().stop_requested())
                                throw work::WorkException(work::WorkError::stopping);
                        };
                        writer->append(offset + used, {block.data(), filled}, check);
                    };
                    co_await work::run(config.workers(), work::WorkKind::file, append);
                    used += filled;
                    filled = 0UZ;
                }
            }
            requireUpload(used == *length);
            auto finish = [&]
            {
                writer->checkpoint(offset, used, digest, prefix_digest);
                auto result = describeUploadRecord(writer->finish());
                writer.reset();
                return json::serialize(result);
            };
            auto result = co_await work::run(config.workers(), work::WorkKind::file, finish);
            response.sendStaticBody(200U, "application/json", result);
        }
        catch (...)
        {
            error_reply = mapUploadFailure();
        }
        if (error_reply)
        {
            if (writer)
            {
                auto cleanup = [&] { writer.reset(); };
                co_await work::run(config.workers(), work::WorkKind::file, cleanup);
            }
            if (!response.responseStarted())
                response.sendStaticBody(error_reply->status_, "application/json",
                                        error_reply->body_);
            else
                response.interrupt();
        }
    }
} // namespace netdisk::controller::http3::detail
