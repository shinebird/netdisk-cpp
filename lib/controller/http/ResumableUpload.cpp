#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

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
        auto receipt(const tx::UploadRecord& r) -> json::object
        {
            return {
                {     "uploadId",          tx::hex(r.id_)},
                { "bytesWritten", std::to_string(r.size_)},
                {       "sha256",      tx::hex(r.digest_)},
                {"committedAtMs",            r.committed_}
            };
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
            if (!r.digest_.empty())
                result["receipt"] = receipt(r);
            return result;
        }
        auto control(core::http::Config& config, std::int64_t owner, std::string_view op,
                     const json::value& body) -> json::object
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
            if (op == "begin")
            {
                const auto mode = field("digestMode", true);
                require(!data.contains("digestMode") || mode == "STREAMING" ||
                        mode == "PRECOMPUTED");
                const auto* confirmed = data.if_contains("confirmed");
                require(!confirmed || confirmed->is_bool());
                require((mode == "PRECOMPUTED") == data.contains("sha256"));
                return describe(service.begin(
                    owner,
                    {tx::binary(field("requestId"), 16), field("directory"), field("fileName"),
                     mode == "PRECOMPUTED" ? tx::binary(field("sha256"), 32) : std::string{},
                     number(field("fileSize")), confirmed && confirmed->as_bool()}));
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
        NETDISK_CONTROLLER_REQUEST(writeUpload)
        {
            const auto owner = std::any_cast<std::int64_t>(extra_data);
            http::request_parser<http::buffer_body> body{std::move(parser)};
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
                auto digest = tx::binary(header("Upload-Part-SHA256"), 32);
                auto length = body.content_length();
                if (!length || body.get().count("Upload-Part-Length"))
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
                auto open = [&] { writer = service->open(owner, id, offset); };
                co_await work::run(config.workers(), work::WorkKind::file, open);
                if (boost::beast::iequals(body.get()[http::field::expect], "100-continue"))
                {
                    http::response<http::empty_body> interim{Status::continue_,
                                                             body.get().version()};
                    co_await http::async_write(stream, interim, boost::cobalt::use_op);
                }
                buffer.reserve(64U * 1024U);
                auto source = core::http::fromHttpBody(stream, buffer, body);
                auto storage = std::make_unique_for_overwrite<char[]>(tx::chunk_bytes);
                std::span<char> block(storage.get(), tx::chunk_bytes);
                std::uint64_t used{};
                std::size_t filled = 0;
                // One request carries precisely one part. Drain the parser before checkpointing.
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
                                               throw work::WorkException(work::WorkError::stopping);
                                       });
                    };
                    co_await work::run(config.workers(), work::WorkKind::file, append);
                    used += filled;
                    filled = 0;
                }
                require(body.is_done() && used == *length);
                auto finish = [&]
                {
                    writer->checkpoint(offset, used, digest);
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
                    const auto action = url.segments().back();
                    auto invoke = [&]
                    { return json::serialize(control(config, connection.user_id_, action, body)); };
                    reply.body_ =
                        co_await work::run(config.workers(), work::WorkKind::file, invoke);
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
