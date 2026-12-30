#include "UploadSession.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/core/http3/Failure.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveDigest.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/service/http3/UploadClient.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    namespace
    {
        namespace tx = service::transfer;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;

        auto number(const json::value& field) -> std::uint64_t
        {
            const auto& text = field.as_string();
            const auto parsed = utils::string::parseUint64({text.data(), text.size()});
            if (!parsed)
                throw std::runtime_error("Invalid archive receipt");
            return *parsed;
        }

        auto readAll(core::http3::ClientStreamHandle& stream, std::size_t limit,
                     std::stop_token stop) -> cobalt::task<std::string>
        {
            std::string body;
            std::array<std::byte, 16UZ * 1024UZ> buf{};
            while (true)
            {
                const std::size_t got = co_await stream.asyncReadData(buf, stop);
                if (got == 0UZ)
                    break;
                if (body.size() + got > limit)
                    throw std::runtime_error("HTTP/3 archive response too large");
                body.append(reinterpret_cast<const char*>(buf.data()), got);
            }
            co_return body;
        }

        [[noreturn]] void reject(unsigned code, std::string_view body, tx::TaskSession* task)
        {
            boost::system::error_code ec;
            auto doc = json::parse(body, ec);
            if (!ec && doc.is_object() && doc.as_object().contains("state") &&
                doc.at("state") == "PARTIAL")
            {
                const auto count = number(doc.at("published"));
                if (task && task->sending_end_ && code == 500U && count &&
                    count <= task->completed_.load())
                    task->published_ = count;
                throw std::runtime_error("Partial archive publication: " + std::to_string(count));
            }
            if (task && code >= 400U && code < 500U)
                task->rejected_ = true;
            if (!ec && doc.is_object())
            {
                if (auto* p = doc.as_object().if_contains("error");
                    p && p->is_string() &&
                    utils::compression::comparisonError(std::string_view(p->as_string())))
                    throw std::runtime_error(std::string(p->as_string()));
            }
            throw std::runtime_error("Archive upload HTTP/3 " + std::to_string(code));
        }

        auto parseReceipt(std::string_view body, const tx::ArchiveUploadTransfer& x)
            -> tx::ArchiveReceipt
        {
            auto doc = json::parse(body);
            if (doc.at("state") != "COMMITTED" ||
                (x.check_ &&
                 std::string_view(doc.at("receiptId").as_string()) != tx::hex(x.check_->id_)))
                throw std::runtime_error("Archive upload not confirmed");
            return {number(doc.at("archiveSize")),
                    number(doc.at("extractedSize")),
                    number(doc.at("fileCount")),
                    number(doc.at("directoryCount")),
                    tx::binary(std::string_view(doc.at("sha256").as_string()), 32),
                    service::http::linkwire::stats(doc),
                    service::http::skipwire::stats(doc),
                    false,
                    {},
                    doc.as_object().contains("incremental")
                        ? std::optional(
                              service::http::decodeIncremental(doc.at("incremental").as_object()))
                        : std::nullopt};
        }

        auto checkArchivePeer(tx::ArchiveUploadTransfer& x, const std::string& token,
                              std::shared_ptr<UploadSession>& session, std::uint16_t port,
                              Attempt& attempt) -> cobalt::task<void>
        {
            auto conn = co_await session->ensureConnected(x.options_, port);
            const auto url = boost::urls::parse_uri(x.options_.server_).value();
            std::vector<std::pair<std::string, std::string>> headers{
                {"username", x.options_.username_},
                {   "token",                token},
            };
            auto stream =
                conn->openStream("GET", url.encoded_authority(), "/service/capabilities", headers);
            const auto resp = co_await stream->asyncReadHeaders(x.options_.stop_);
            if (resp.status_code_ != 200U)
                attempt.response_started_ = true;
            const auto body = co_await readAll(*stream, 512UZ * 1024UZ, x.options_.stop_);
            stream->close();
            if (resp.status_code_ != 200U)
            {
                if (x.task_ && resp.status_code_ >= 400U && resp.status_code_ < 500U)
                    x.task_->rejected_ = true;
                throw std::runtime_error("Archive capabilities unavailable");
            }
            auto doc = json::parse(body);
            const auto* h3 = doc.as_object().if_contains("http3");
            const bool h3_upload = h3 && h3->is_object() &&
                                   h3->as_object().if_contains("upload") != nullptr &&
                                   h3->as_object().at("upload") == true;
            if (!h3_upload)
                throw std::runtime_error("Server does not advertise HTTP/3 upload support");
            const auto* enabled = doc.as_object().if_contains("uploadArchive");
            if (enabled && *enabled == true && doc.at("version") == 1 &&
                (x.request_.conflict_ !=
                     utils::compression::ArchiveConflictPolicy::skip_identical ||
                 service::http::skipwire::supports(doc, "skipIdentical")) &&
                (x.request_.conflict_ !=
                     utils::compression::ArchiveConflictPolicy::overwrite_if_different ||
                 service::http::skipwire::supports(doc, "overwriteIfDifferent")) &&
                (x.request_.conflict_ != utils::compression::ArchiveConflictPolicy::skip ||
                 service::http::skipwire::supports(doc)) &&
                (!x.plan_.links_ ||
                 service::http::linkwire::supports(
                     doc.as_object().if_contains("archiveLinks"), true, x.plan_.profile_->method_,
                     x.request_.links_ == service::http::linkwire::Mode::copy)))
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
                        {
                            x.enableReceipts(service::http::lookupArchive);
                        }
                        co_return;
                    }
                }
            }
            if (x.task_)
                x.task_->rejected_ = true;
            throw std::runtime_error("Unsupported archive upload or compression profile");
        }

        struct ArchivePeer
        {
                const std::string& token_;
                std::shared_ptr<UploadSession>& session_;
                std::uint16_t port_;
                Attempt& attempt_;

                auto send(tx::ArchiveUploadTransfer& x) -> cobalt::task<tx::ArchiveReceipt>
                {
                    co_await checkArchivePeer(x, token_, session_, port_, attempt_);
                    const auto executor = co_await cobalt::this_coro::executor;
                    const auto url = boost::urls::parse_uri(x.options_.server_).value();
                    const auto& profile = *x.plan_.profile_;
                    const bool tar = profile.method_ == "tar";
                    using Block = utils::compression::TarBlockSize;
                    const auto block = tar ? Block::large : Block::medium;
                    const auto capacity = static_cast<std::size_t>(block);

                    auto conn = co_await session_->ensureConnected(x.options_, port_);
                    std::vector<std::pair<std::string, std::string>> headers{
                        {    "username",       x.options_.username_},
                        {       "token",                     token_},
                        {"content-type", "application/octet-stream"},
                    };
                    if (x.plan_.links_)
                    {
                        headers.emplace_back("netdisk-archive-links", "1");
                        headers.emplace_back(
                            "netdisk-archive-link-fallback",
                            x.request_.links_ == utils::compression::ArchiveLinks::copy ? "copy"
                                                                                        : "error");
                    }
                    if (x.request_.plan_)
                    {
                        headers.emplace_back(
                            "netdisk-archive-incremental",
                            json::serialize(service::http::encodeTicket(x.request_.plan_->key_)));
                    }
                    else
                    {
                        const std::string key =
                            x.request_.conflict_ ==
                                    utils::compression::ArchiveConflictPolicy::skip_identical
                                ? "netdisk-archive-skip-identical-directory"
                            : x.request_.conflict_ == utils::compression::ArchiveConflictPolicy::
                                                          overwrite_if_different
                                ? "netdisk-archive-overwrite-if-different-directory"
                            : x.request_.conflict_ ==
                                    utils::compression::ArchiveConflictPolicy::skip
                                ? "netdisk-archive-skip-existing-directory"
                            : x.plan_.links_ ? "netdisk-archive-linked-directory"
                                             : "netdisk-archive-directory";
                        headers.emplace_back(
                            key, utils::url::encodeBase64(x.request_.directory_).value());
                    }
                    headers.emplace_back("netdisk-archive-method", profile.method_);
                    if (!profile.codec_.empty())
                        headers.emplace_back("netdisk-archive-codec", profile.codec_);
                    headers.emplace_back("netdisk-archive-level", std::to_string(x.plan_.level_));
                    headers.emplace_back(
                        "netdisk-archive-confirmed",
                        x.request_.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite
                            ? "true"
                            : "false");
                    if (x.check_)
                        headers.emplace_back("netdisk-archive-receipt-id", tx::hex(x.check_->id_));
                    // RFC 9114 forbids Transfer-Encoding: chunked on HTTP/3; use Trailer only.
                    headers.emplace_back("expect", "100-continue");
                    headers.emplace_back("trailer", "content-digest");

                    attempt_.write_submitted_ = true;
                    auto stream = conn->openStreamingStream("POST", url.encoded_authority(),
                                                            "/service/file/upload/archive", headers,
                                                            /*expect_trailers=*/true);
                    const unsigned interim = co_await stream->asyncReadInterim(x.options_.stop_);
                    if (interim != 100U)
                    {
                        const auto resp = co_await stream->asyncReadHeaders(x.options_.stop_);
                        const auto err_body = co_await readAll(*stream, 65536UZ, x.options_.stop_);
                        stream->close();
                        reject(resp.status_code_, err_body, x.task_.get());
                    }

                    x.start(executor, block);
                    bool terminating = false;
                    bool response_complete = false;
                    tx::ArchiveReceipt result;
                    auto transmit = [&]() -> cobalt::task<void>
                    {
                        std::vector<char> buf(capacity);
                        while (const auto n = co_await x.read(buf))
                        {
                            co_await stream->asyncWriteData(
                                std::span(reinterpret_cast<const std::byte*>(buf.data()), n), false,
                                x.options_.stop_);
                            x.advance(n);
                        }
                        co_await x.prepareCommit();
                        if (x.options_.stop_.stop_requested())
                            throw std::runtime_error("Archive stopped");
                        terminating = true;
                        if (x.task_)
                        {
                            x.task_->count_ = x.task_->completed_.load();
                            x.task_->sending_end_ = true;
                        }
                        co_await stream->asyncWriteData({}, true, x.options_.stop_);
                        std::vector<std::pair<std::string, std::string>> trailers{
                            {"content-digest", service::http::contentDigest(x.digest())},
                        };
                        stream->submitTrailers(trailers);
                    };
                    auto receive = [&]() -> cobalt::task<void>
                    {
                        const auto resp = co_await stream->asyncReadHeaders(x.options_.stop_);
                        const auto body = co_await readAll(*stream, 65536UZ, x.options_.stop_);
                        response_complete = true;
                        if (resp.status_code_ != 200U)
                            reject(resp.status_code_, body, x.task_.get());
                        if (!terminating)
                            throw std::runtime_error("Premature archive response");
                        result = parseReceipt(body, x);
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
                            stream->close();
                        }
                    };
                    co_await cobalt::join(guard(transmit()), guard(receive()));
                    stream->close();
                    if (failure)
                    {
                        bool lost = false;
                        try
                        {
                            std::rethrow_exception(failure);
                        }
                        catch (const core::http3::Failure& failure_info)
                        {
                            lost = failure_info.unavailable() ||
                                   failure_info.kind() == core::http3::FailureKind::stream_reset;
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

    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token,
                       std::shared_ptr<UploadSession>& session, std::uint16_t port,
                       Attempt& attempt) -> cobalt::task<client::ArchiveUploadResult>
    {
        if (!session)
            session = std::make_shared<UploadSession>();
        ArchivePeer peer{token, session, port, attempt};
        co_return co_await tx::runArchiveUpload(
            options, workers, request, pro::make_proxy_view<tx::ArchiveUploadTransport>(peer));
    }
} // namespace netdisk::service::http3
