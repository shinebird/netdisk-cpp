#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <array>
#include <charconv>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>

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
        auto fields(const Parser& body) -> tx::ArchiveUploadHeader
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
            auto dest = utils::url::decodeBase64(one("Netdisk-Archive-Directory"));
            require(dest.has_value());
            h.directory_ = std::move(*dest);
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
                h.confirmed_ = flag == "true";
            }
            return h;
        }

        struct Source
        {
                core::http::SSLSocketType& stream_;
                boost::beast::flat_buffer& buffer_;
                Parser& body_;
                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    if (body_.get().count(Field::expect))
                    {
                        http::response<http::empty_body> interim{Status::continue_, 11};
                        co_await http::async_write(stream_, interim, cobalt::use_op);
                    }
                    buffer_.reserve(64U * 1024U);
                    auto source = core::http::fromHttpBody(stream_, buffer_, body_);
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
        auto success(const tx::ArchiveReceipt& receipt) -> Reply
        {
            return {
                Status::ok, json::serialize(json::object{
                                                         {"state", "COMMITTED"},
                                                         {"archiveSize", std::to_string(receipt.archive_size_)},
                                                         {"extractedSize", std::to_string(receipt.extracted_size_)},
                                                         {"fileCount", std::to_string(receipt.files_)},
                                                         {"directoryCount", std::to_string(receipt.directories_)},
                                                         {"sha256", tx::hex(receipt.digest_)}}
                 )
            };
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
            Parser body{std::move(parser)};
            try
            {
                auto header = fields(body);
                Source source{stream, buffer, body};
                const auto result = co_await tx::receiveArchive(
                    config.workers(), header, pro::make_proxy_view<tx::ArchiveUploadSource>(source),
                    config.workers().stopToken());
                extra_data = success(result);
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
        NETDISK_CONTROLLER_RESPONSE(uploadArchive)
        {
            const auto& reply = std::any_cast<const Reply&>(extra_data);
            co_await connection.staticBodyReply(reply.status_, reply.body_, reply.body_.size(),
                                                "application/json", config);
        }
    } // namespace response
} // namespace netdisk::controller::http
