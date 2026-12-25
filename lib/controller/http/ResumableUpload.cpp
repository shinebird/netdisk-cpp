#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/FileDelta.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"

#include <charconv>
#include <span>
#include <string_view>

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
                if (boost::beast::iequals(body.get()[http::field::expect], "100-continue"))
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
                    while (const auto n = co_await source(block.subspan(filled)))
                    {
                        require(n <= *length - used - filled);
                        filled += n;
                        if (filled < block.size() && used + filled < *length)
                            continue;
                        auto append = [&]
                        {
                            writer->append(offset + used, {block.data(), filled},
                                           [&]
                                           {
                                               if (config.workers().stopToken().stop_requested())
                                                   throw work::WorkException(
                                                       work::WorkError::stopping);
                                           });
                        };
                        co_await work::run(config.workers(), work::WorkKind::file, append);
                        used += filled;
                        filled = 0;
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
