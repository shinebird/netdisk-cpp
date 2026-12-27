#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/utils/ssl/TlsBuffer.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <array>
#include <charconv>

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
        using Parser = http::request_parser<http::buffer_body>;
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
            const auto& req = body.get();
            auto one = [&](boost::beast::string_view key) -> std::string_view
            {
                require(req.count(key) == 1);
                return req[key];
            };
            require(req.version() == 11 && body.chunked() && !req.count(Field::content_length) &&
                    !req.count(Field::content_encoding) && !req.count(Field::content_digest) &&
                    boost::beast::iequals(one("Transfer-Encoding"), "chunked") &&
                    boost::beast::iequals(one("Trailer"), "Content-Digest") &&
                    boost::beast::iequals(one("Content-Type"), "application/octet-stream"));
            if (req.count(Field::expect))
                require(boost::beast::iequals(one("Expect"), "100-continue"));
            tx::ArchiveUploadHeader h;
            using Mode = utils::compression::ArchiveLinks;
            if (req.count("Netdisk-Archive-Links"))
            {
                require(one("Netdisk-Archive-Links") == "1" &&
                        !req.count("Netdisk-Archive-Directory"));
                const auto fallback = one("Netdisk-Archive-Link-Fallback");
                require(fallback == "copy" || fallback == "error");
                h.links_ = fallback == "copy" ? Mode::copy : Mode::strict;
            }
            else
                require(!req.count("Netdisk-Archive-Linked-Directory") &&
                        !req.count("Netdisk-Archive-Link-Fallback"));
            constexpr auto existing = "Netdisk-Archive-Skip-Existing-Directory";
            constexpr auto identical = "Netdisk-Archive-Skip-Identical-Directory";
            constexpr auto different = "Netdisk-Archive-Overwrite-If-Different-Directory";
            constexpr auto directory = "Netdisk-Archive-Directory";
            constexpr auto linked = "Netdisk-Archive-Linked-Directory";
            require(req.count(existing) + req.count(identical) + req.count(different) +
                        req.count(directory) + req.count(linked) +
                        req.count("Netdisk-Archive-Incremental") ==
                    1);
            using Policy = utils::compression::ArchiveConflictPolicy;
            const char* field = h.links_ == Mode::off ? directory : linked;
            if (req.count(existing))
            {
                field = existing;
                h.conflict_ = Policy::skip;
            }
            if (req.count(identical))
            {
                field = identical;
                h.conflict_ = Policy::skip_identical;
            }
            if (req.count(different))
            {
                field = different;
                h.conflict_ = Policy::overwrite_if_different;
            }
            require(utils::compression::validConflictPolicy(h.conflict_, h.links_));

            if (req.count("Netdisk-Archive-Incremental"))
            {
                require(tasks && h.links_ == Mode::off);
                auto key = service::http::decodeTicket(
                    json::parse(one("Netdisk-Archive-Incremental")).as_object());
                h.plan_ = tasks->incremental_.consume(owner, key, false);
                h.directory_ = h.plan_->target_.directory_;
                h.conflict_ = h.plan_->target_.conflict_;
            }
            else
            {
                auto dest = utils::url::decodeBase64(one(field));
                require(dest.has_value());
                h.directory_ = std::move(*dest);
            }
            h.method_ = one("Netdisk-Archive-Method");
            if (req.count("Netdisk-Archive-Codec"))
                h.codec_ = one("Netdisk-Archive-Codec");
            if (req.count("Netdisk-Archive-Level"))
            {
                auto value = one("Netdisk-Archive-Level");
                int level{};
                auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), level);
                require(ec == std::errc{} && end == value.data() + value.size());
                h.level_ = level;
            }
            if (req.count("Netdisk-Archive-Confirmed"))
            {
                auto flag = one("Netdisk-Archive-Confirmed");
                require(flag == "true" || flag == "false");
                require(!skipsExisting(h.conflict_) || flag == "false");
                if (flag == "true")
                    h.conflict_ = Policy::overwrite;
            }
            if (req.count("Netdisk-Archive-Receipt-Id"))
                h.receipt_id_ = tx::binary(one("Netdisk-Archive-Receipt-Id"), 16);
            return h;
        }

        struct Source
        {
                core::http::SSLSocketType& stream_;
                boost::beast::flat_buffer& buffer_;
                Parser& body_;
                tx::TransferFlow flow_;
                std::stop_token stop_;
                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    if (body_.get().count(Field::expect))
                    {
                        http::response<http::empty_body> interim{Status::continue_, 11};
                        co_await http::async_write(stream_, interim, cobalt::use_op);
                    }
                    const bool upgraded = utils::ssl::swapTlsBuffers(stream_, 64UZ * 1024, 0);
                    boost::scope::scope_exit restore_tls(
                        [&]
                        {
                            if (upgraded && body_.get().keep_alive())
                                (void)utils::ssl::swapTlsBuffers(stream_, 0, 0);
                        });
                    buffer_.reserve(64U * 1024U);
                    auto source = service::http::pacedSource(
                        core::http::fromHttpBody(stream_, buffer_, body_), flow_, stop_);
                    std::array<char, 64 * 1024> block;
                    while (auto n = co_await source(block))
                    {
                        if (!co_await receiver.append(receiver.received(),
                                                      std::span(block).first(n)))
                            co_return std::string{};
                    }
                    require(body_.is_done() && body_.get().count(Field::content_digest) == 1);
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
            try
            {
                auto header = fields(body, config.tasks_, std::any_cast<std::int64_t>(extra_data));
                if (header.links_ != utils::compression::ArchiveLinks::off &&
                    (!config.tasks_ || !config.tasks_->allow_archive_links_))
                    throw tx::UploadError(tx::Issue::denied, "Link restoration disabled");
                header.owner_ = std::any_cast<std::int64_t>(extra_data);
                if (config.tasks_)
                    header.receipts_ = &config.tasks_->receipts_;
                Source source{stream, buffer, body, flow, config.workers().stopToken()};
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
                if (!body.is_done())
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
