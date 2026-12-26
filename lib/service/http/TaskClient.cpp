#include "netdisk-cpp/service/http/TaskClient.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"

#include <charconv>
#include <chrono>
#include <utility>

#include <boost/asio/steady_timer.hpp>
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
        namespace wire = boost::beast::http;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        using tx::TaskAction;
        using tx::TaskRefused;

        auto bytes(const json::value& input) -> std::uint64_t
        {
            const auto& text = input.as_string();
            std::uint64_t n{};
            const auto end = text.data() + text.size();
            const auto [ptr, err] = std::from_chars(text.data(), end, n);
            if (err != std::errc{} || ptr != end)
                throw std::runtime_error("Invalid task byte count");
            return n;
        }
        auto decode(const json::value& value) -> tx::TaskSnapshot
        {
            const auto& doc = value.as_object();
            tx::TaskSnapshot out;
            if (auto* restored = doc.if_contains("restored"))
                out.restored_ = restored->as_bool();
            if (auto* incomplete = doc.if_contains("progressIncomplete"))
                out.progress_incomplete_ = incomplete->as_bool();
            if (auto* verify = doc.if_contains("canVerify"))
                out.can_verify_ = verify->as_bool();
            if (auto* id = doc.if_contains("receiptId"))
            {
                out.receipt_id_ = tx::binary(id->as_string(), 16);
                out.recovered_ = doc.at("receiptRecovered").as_bool();
            }
            out.id_ = doc.at("taskId").as_string();
            if (auto* instance = doc.if_contains("instanceId"))
                out.instance_id_ = instance->as_string();
            if (auto* hidden = doc.if_contains("hidden"))
                out.hidden_ = hidden->as_bool();
            if (auto* proxy = doc.if_contains("proxyType"))
                out.proxy_type_ = proxy->as_string();

            if (auto* rec = doc.if_contains("archiveResume"))
            {
                auto& o = rec->as_object();
                out.resume_id_ = o.at("id").as_string();
                out.previous_task_ = o.at("previousTask").as_string();
                out.can_resume_ = o.at("canResume").as_bool();
                out.retained_files_ = o.at("retainedFiles").to_number<std::uint64_t>();
                out.retained_bytes_ = o.at("retainedBytes").to_number<std::uint64_t>();
            }
            if (auto* phase = doc.if_contains("deltaPhase"))
                out.delta_phase_ = phase->as_string();
            if (auto* n = doc.if_contains("tlsHelloRecordBytes"))
                out.hello_bytes_ = n->to_number<unsigned>();
            if (doc.contains("limitVersion"))
            {
                out.limit_ = doc.at("limitBytesPerSecond").to_number<std::uint64_t>();
                out.limit_version_ = doc.at("limitVersion").to_number<std::uint32_t>();
                out.effective_limit_ =
                    doc.at("effectiveLimitBytesPerSecond").to_number<std::uint64_t>();
                out.rate_limited_ = doc.at("rateLimited").as_bool();
                out.throttle_wait_ms_ = doc.at("throttleWaitMs").to_number<std::uint64_t>();
            }
            if (doc.contains("displayName") || doc.contains("nameVersion"))
            {
                out.display_name_ = doc.at("displayName").as_string();
                const auto version = doc.at("nameVersion").as_int64();
                if (!std::in_range<std::uint32_t>(version))
                    throw std::runtime_error("Invalid task name version");
                out.name_version_ = static_cast<std::uint32_t>(version);
            }
            const auto& kind = doc.at("kind").as_string();
            if (kind == "BATCH_UPLOAD")
                out.kind_ = tx::TaskKind::batch_upload;
            else if (kind != "DOWNLOAD_AND_EXTRACT")
                throw std::runtime_error("Unknown task kind");
            using enum tx::TaskState;
            const auto& state = doc.at("state").as_string();
            if (state == "QUEUED")
                out.state_ = queued;
            else if (state == "RUNNING")
                out.state_ = running;
            else if (state == "STOPPING")
                out.state_ = stopping;
            else if (state == "STOPPED")
                out.state_ = stopped;
            else if (state == "FAILED")
                out.state_ = failed;
            else if (state == "SUCCEEDED")
                out.state_ = succeeded;
            else if (state == "UNCERTAIN")
                out.state_ = uncertain;
            else
                throw std::runtime_error("Unknown task state");
            const bool skip = doc.contains("skipExisting") && doc.at("skipExisting").as_bool();
            if (auto p = doc.if_contains("peerProtocol"))
            {
                if (*p == "grpc")
                {
                    out.peer_protocol_ = tx::PeerProtocol::grpc;
                    out.conflict_ =
                        utils::compression::archiveConflict(doc.at("confirmed").as_bool(), skip);
                }
                else if (*p == "http")
                    out.peer_protocol_ = tx::PeerProtocol::https;
                else
                    throw std::runtime_error("Unknown task peer protocol");
            }
            const auto* detail = &doc;
            if (auto* pull = doc.if_contains("archivePull"))
            {
                if (doc.contains("archiveReceipt") || doc.contains("publishedFiles") ||
                    doc.contains("confirmed") || doc.contains("peerProtocol"))
                    throw std::runtime_error("Mixed task receipts");
                detail = &pull->as_object();
                const auto& protocol = detail->at("protocol").as_string();
                if (protocol != "grpc" && protocol != "http")
                    throw std::runtime_error("Unknown archive source protocol");
                out.pull_protocol_ =
                    protocol == "grpc" ? tx::PeerProtocol::grpc : tx::PeerProtocol::https;
                out.conflict_ =
                    utils::compression::archiveConflict(detail->at("confirmed").as_bool(), skip);
                out.digest_verified_ = detail->at("digestVerified").as_bool();
            }
            if (auto* verified = doc.if_contains("verifiedHttpsUpload"))
            {
                if (out.peer_protocol_ != tx::PeerProtocol::https ||
                    doc.contains("archiveReceipt") || doc.contains("publishedFiles") ||
                    doc.contains("confirmed"))
                    throw std::runtime_error("Invalid verified HTTPS upload");
                out.verified_https_ = true;
                detail = &verified->as_object();
                out.conflict_ =
                    utils::compression::archiveConflict(detail->at("confirmed").as_bool(), skip);
            }
            if (auto p = detail->if_contains(detail == &doc ? "archiveReceipt" : "receipt"))
                out.receipt_ = tx::ArchiveReceipt{
                    bytes(p->at("archiveSize")),
                    bytes(p->at("extractedSize")),
                    bytes(p->at("fileCount")),
                    bytes(p->at("directoryCount")),
                    tx::binary(p->at("sha256").as_string(), 32),
                    linkwire::stats(*p),
                    skipwire::stats(*p),
                    false,
                    {},
                    p->as_object().contains("incremental")
                        ? std::optional(decodeIncremental(p->at("incremental").as_object()))
                        : std::nullopt};
            if (auto p = detail->if_contains("publishedFiles"))
                out.published_ = bytes(*p);
            if (skip && out.conflict_ != utils::compression::ArchiveConflictPolicy::skip)
                throw std::runtime_error("Unexpected skip policy");
            if (auto p = doc.if_contains("conflictPolicy"))
            {
                if (!skip)
                    throw std::runtime_error("Missing skip mode");
                out.conflict_ = utils::compression::comparisonPolicy(p->as_string());
            }
            if (auto p = doc.if_contains("comparedBytes"))
                out.compared_ = bytes(*p);
            out.skipping_ = skipwire::stats(doc, "skipping");
            out.created_ = doc.at("createdAtMs").to_number<std::int64_t>();
            if (auto p = doc.if_contains("startedAtMs"))
                out.started_ = p->to_number<std::int64_t>();
            if (auto p = doc.if_contains("finishedAtMs"))
                out.finished_ = p->to_number<std::int64_t>();
            if (auto p = doc.if_contains("errorCode"))
                out.error_ = p->as_string();
            const auto& progress = doc.at("progress").as_object();
            out.file_ = progress.at("currentFile").as_string();
            out.written_ = bytes(progress.at("currentFileBytes"));
            out.files_ = progress.at("processedFiles").to_number<std::uint64_t>();
            out.transferred_ = bytes(progress.at("transferredBytes"));
            out.processed_ = bytes(progress.at("processedBytes"));
            if (auto p = progress.if_contains("currentFileSize"))
                out.size_ = bytes(*p);
            if (auto p = progress.if_contains("totalFiles"))
                out.count_ = p->to_number<std::uint64_t>();
            if (auto p = progress.if_contains("receivedFiles"))
                out.received_ = p->to_number<std::uint64_t>();
            return out;
        }

        auto supportsTree(const json::value* tree, std::size_t entries, std::size_t size) -> bool
        {
            if (!tree || !tree->is_object())
                return false;
            const auto& obj = tree->as_object();
            const auto* version = obj.if_contains("version");
            const auto* count = obj.if_contains("maxSelections");
            const auto* limit = obj.if_contains("maxRequestBytes");
            if (!version || *version != tx::archive_tree_version || !count || !limit)
                return false;
            const auto selections = count->try_to_number<std::size_t>();
            const auto bytes = limit->try_to_number<std::size_t>();
            return selections && *selections >= entries && bytes && *bytes >= size;
        }

        void writeSelection(json::object& obj, const tx::TaskRequest& in)
        {
            if (in.links_ != linkwire::Mode::off)
            {
                obj["preserveLinks"] = true;
                obj["linkFallback"] = in.links_ == linkwire::Mode::copy ? "copy" : "error";
            }
            if (in.base_path_)
                obj["tree"] = json::object{
                    {"basePath",              *in.base_path_},
                    {   "paths", json::value_from(in.paths_)}
                };
            else
                obj["paths"] = json::value_from(in.paths_);
        }

        void writeOutbound(json::object& doc, const tx::TaskRequest& in, bool verify)
        {
            if (!in.proxy_type_.empty())
            {
                json::object proxy{
                    {"type", in.proxy_type_},
                    {"host", in.proxy_host_},
                    {"port", in.proxy_port_}
                };
                if (!in.proxy_username_.empty())
                {
                    proxy["username"] = in.proxy_username_;
                    proxy["password"] = in.proxy_password_;
                }
                if (verify || in.hello_bytes_ || in.pull_port_ || in.peer_grpc_port_ ||
                    in.verified_https_port_)
                    doc["outbound"].emplace_object()["proxy"] = std::move(proxy);
                else
                    doc["proxy"] = std::move(proxy);
            }
            if (in.hello_bytes_)
            {
                if (!doc.contains("outbound"))
                    doc["outbound"].emplace_object();
                doc.at("outbound").as_object()["tlsHelloRecordBytes"] = *in.hello_bytes_;
            }
        }
        auto encode(const tx::TaskRequest& in) -> json::object
        {
            using Policy = utils::compression::ArchiveConflictPolicy;
            const bool overwrite = in.conflict_ == Policy::overwrite;
            const auto destination = skipwire::destination(in.conflict_);
            json::object doc{
                {   "taskId",          in.id_},
                {destination, in.destination_}
            };
            if (in.resume_)
            {
                doc.erase(destination);
                doc["resumeDestination"] = json::object{
                    {   "directory",              in.destination_},
                    {      "policy", comparisonName(in.conflict_)},
                    {       "delta",                    in.delta_},
                    {"previousTask",            in.previous_task_}
                };
            }
            else if (in.incremental_)
            {
                doc.erase(destination);
                doc[in.delta_ ? "deltaDestination" : "incrementalDestination"] = json::object{
                    {"directory",              in.destination_},
                    {   "policy", comparisonName(in.conflict_)}
                };
            }
            if (!in.display_name_.empty())
                doc["displayName"] = in.display_name_;
            if (in.kind_ == tx::TaskKind::batch_upload)
            {
                if (in.uploadMode() != tx::UploadMode::legacy_https)
                    doc[in.verified_https_port_ ? "verifiedHttpsTarget" : "grpcTarget"] =
                        json::object{
                            {     "host",                                             in.host_},
                            {     "port", in.verified_https_port_.value_or(in.peer_grpc_port_)},
                            {"confirmed",                                            overwrite}
                    };
                else
                {
                    doc["host"] = in.host_;
                    if (in.java_compatible_)
                        doc["javaCompatible"] = true;
                }
                doc["username"] = in.username_;
                doc["token"] = in.token_;
                writeSelection(doc, in);
                doc["method"] = in.method_;
                doc["codec"] = in.codec_;
                doc["level"] = in.level_;
            }
            else if (in.pull_port_)
            {
                auto& peer = doc["peerArchive"].emplace_object();
                peer["protocol"] = in.peer_protocol_ == tx::PeerProtocol::grpc ? "grpc" : "http";
                peer["host"] = in.host_;
                peer["port"] = *in.pull_port_;
                peer["username"] = in.username_;
                peer["token"] = in.token_;
                writeSelection(peer, in);
                peer["method"] = in.method_;
                peer["codec"] = in.codec_;
                peer["level"] = in.level_;
                peer["confirmed"] = overwrite;
                if (!in.expected_.empty())
                    peer["sha256"] = tx::hex(in.expected_);
            }
            else
                doc["source"] = in.source_;
            writeOutbound(doc, in, false);
            return doc;
        }

        void checkStatus(unsigned status)
        {
            switch (status)
            {
            case 400:
                throw TaskRefused("Invalid task request");
            case 401:
                throw TaskRefused("Login expired");
            case 403:
                throw TaskRefused("Permission denied");
            case 404:
                throw TaskRefused("Task or endpoint not found");
            case 413:
                throw TaskRefused("Task request too large");
            case 429:
                throw TaskRefused("Task queue full");
            case 503:
                throw tx::TaskUnavailable("Task server unavailable");
            default:
                throw std::runtime_error("Task request failed with HTTP status " +
                                         std::to_string(status));
            }
        }

        class Channel
        {
                const client::ClientOptions& options_;
                const std::string& token_;
                utils::ssl::ClientTLS tls_;
                std::stop_source stop_;
                std::unique_ptr<TransferConnection> connection_;
                boost::beast::flat_buffer buffer_;

            public:
                Channel(const client::ClientOptions& options, const std::string& token)
                    : options_(options), token_(token), tls_(true, options.trust_)
                {
                }

                auto request(std::string_view path, const json::object& data,
                             unsigned expected = 200, bool legacy = false, std::string_view id = {})
                    -> cobalt::task<json::value>
                {
                    if (options_.stop_.stop_requested())
                        throw std::runtime_error("Task command cancelled");
                    const auto ex = co_await cobalt::this_coro::executor;
                    auto authority = boost::urls::parse_uri(options_.server_).value().authority();
                    const bool get = path == "/service/capabilities";
                    wire::request<wire::string_body> req(get ? wire::verb::get : wire::verb::post,
                                                         path, 11);
                    req.set(wire::field::host, authority.buffer());
                    req.set("username", options_.username_);
                    req.set("Token", token_);
                    if (!id.empty())
                        req.set("Netdisk-Preflight-Id", id);
                    if (!get)
                    {
                        req.set(wire::field::content_type, "application/json");
                        req.body() = json::serialize(data);
                        if (req.body().size() > 1024U * 1024U)
                            throw TaskRefused("Task request too large");
                        req.prepare_payload();
                    }
                    const auto pool_key =
                        makePoolKey(authority, options_.outbound_, options_.trust_);
                    for (bool retry = true;; retry = false)
                    {
                        bool reused = connection_ != nullptr;
                        if (!connection_)
                        {
                            stop_ = std::stop_source{};
                            if (auto pooled = core::http::ConnectionPool::take(ex, pool_key))
                            {
                                connection_ = std::make_unique<TransferConnection>(
                                    ex, std::move(pooled), authority, stop_.get_token());
                                reused = true;
                            }
                            else
                            {
                                connection_ = std::make_unique<TransferConnection>(
                                    ex, tls_, authority, stop_.get_token());
                            }
                        }
                        std::stop_callback cancel(options_.stop_,
                                                  [s = stop_]() mutable { s.request_stop(); });
                        boost::asio::steady_timer deadline(ex, std::chrono::seconds(60));
                        if (!path.starts_with("/service/transfer/preflight/"))
                            deadline.async_wait(
                                [s = stop_](boost::system::error_code ec) mutable
                                {
                                    if (!ec)
                                        s.request_stop();
                                });
                        wire::response_parser<wire::string_body> res;
                        res.body_limit(path.starts_with("/service/transfer/preflight/")
                                           ? tx::manifest_bytes
                                           : 4U * 1024U * 1024U);
                        try
                        {
                            auto& stream = connection_->stream();
                            if (!stream.next_layer().is_open())
                                co_await connection_->connect(true, options_.outbound_);
                            co_await wire::async_write(stream, req, cobalt::use_op);
                            co_await wire::async_read(stream, buffer_, res, cobalt::use_op);
                            if (res.keep_alive() && !buffer_.size() &&
                                !options_.stop_.stop_requested())
                            {
                                core::http::ConnectionPool::put(ex, pool_key,
                                                                connection_->releaseStream());
                            }
                            connection_.reset();
                            const auto code = res.get().result_int();
                            if (legacy && (code == 404 || code == 405))
                                co_return json::value{};
                            if (code == 409 && path == "/service/transfer/rename")
                                throw TaskRefused(
                                    "Task instance or name has changed. Refresh before editing.");
                            if (code != expected)
                                checkStatus(code);
                            auto doc = json::parse(res.get().body());
                            if (!doc.is_object())
                                throw std::runtime_error("Invalid task reply");
                            co_return doc;
                        }
                        catch (const boost::system::system_error& error)
                        {
                            connection_.reset();
                            buffer_.consume(buffer_.size());
                            if (retry && reused && get && !res.got_some() &&
                                idleDisconnect(error.code()) && !options_.stop_.stop_requested())
                                continue;
                            throw;
                        }
                        catch (...)
                        {
                            connection_.reset();
                            buffer_.consume(buffer_.size());
                            throw;
                        }
                    }
                }

                auto features() -> cobalt::task<tx::TaskCapabilities>
                {
                    auto doc = co_await request("/service/capabilities", {});
                    if (doc.at("version") != 1 || !doc.try_at("transferTasks") ||
                        doc.at("transferTasks") != true)
                        throw TaskRefused("Server does not support background tasks");
                    tx::TaskCapabilities result;
                    const auto* links = doc.as_object().if_contains("backgroundArchiveLinks");
                    result.skip_identical_ = skipwire::supports(doc, "skipIdentical");
                    result.overwrite_if_different_ =
                        skipwire::supports(doc, "overwriteIfDifferent");
                    result.skip_push_ = skipwire::supports(doc, "backgroundPush");
                    result.skip_pull_ = skipwire::supports(doc, "backgroundPull");
                    result.linked_push_ = linkwire::supports(links, false);
                    result.linked_pull_ = linkwire::supports(links, true);
                    result.archive_tree_ =
                        supportsTree(doc.as_object().if_contains("backgroundArchiveTree"),
                                     tx::archive_tree_selections, tx::archive_request_bytes);
                    if (auto n = doc.try_at("transferLimits"); n && n->is_object())
                        result.rate_limit_ = n->at("version") == 1 && n->at("taskRate") == true &&
                                             n->at("dynamicTaskRate") == true;
                    if (auto n = doc.try_at("taskNaming"); n && n->is_object())
                        result.naming_ = n->at("version") == 1 && n->at("rename") == true &&
                                         n->at("maxBytes") == tx::task_name_bytes &&
                                         n->at("maxCodePoints") == tx::task_name_points;
                    if (auto m = doc.try_at("taskManagement");
                        m && m->is_object() && m->try_at("version") && m->at("version") == 1 &&
                        m->at("batchStop") == true && m->at("historyVisibility") == true)
                        result.management_limit_ = m->at("maxItems").to_number<std::size_t>();
                    if (auto ws = doc.try_at("taskListWebSocket"); ws && ws->is_object())
                        result.task_list_websocket_ =
                            ws->try_at("version") && ws->at("version") == 1;
                    result.upload_ = doc.try_at("backgroundBatchUpload") &&
                                     doc.at("backgroundBatchUpload") == true;
                    result.extract_ = doc.try_at("backgroundExtraction") &&
                                      doc.at("backgroundExtraction") == true;
                    result.outbound_ = doc.try_at("outboundVersion") &&
                                       doc.at("outboundVersion").to_number<unsigned>() >= 1;
                    result.verified_https_upload_ = doc.try_at("backgroundVerifiedHttpsUpload") &&
                                                    doc.at("backgroundVerifiedHttpsUpload") == true;
                    result.grpc_upload_ = doc.try_at("backgroundGrpcUpload") &&
                                          doc.at("backgroundGrpcUpload") == true;
                    result.pull_ = doc.try_at("backgroundArchivePull") &&
                                   doc.at("backgroundArchivePull") == true;
                    result.grpc_pull_ =
                        doc.try_at("backgroundGrpcPull") && doc.at("backgroundGrpcPull") == true;
                    if (result.upload_ || result.pull_)
                        for (const auto& p : doc.at("download").as_array())
                            result.profiles_.push_back({std::string(p.at("method").as_string()),
                                                        std::string(p.at("codec").as_string()),
                                                        p.at("minLevel").to_number<int>(),
                                                        p.at("maxLevel").to_number<int>()});
                    co_return result;
                }
                auto setRate(const tx::TaskRateRequest& in) -> cobalt::task<tx::TaskSnapshot>
                {
                    json::object body{
                        {             "taskId",          in.task_.id_},
                        {         "instanceId", in.task_.instance_id_},
                        {"limitBytesPerSecond",              in.rate_},
                        {       "limitVersion",  in.expected_version_}
                    };
                    auto doc = co_await request("/service/transfer/limit", body);
                    co_return decode(doc);
                }
                auto rename(const tx::RenameTaskRequest& in) -> cobalt::task<tx::TaskSnapshot>
                {
                    json::object body{
                        {             "taskId",          in.task_.id_},
                        {         "instanceId", in.task_.instance_id_},
                        {        "displayName",      in.display_name_},
                        {"expectedNameVersion",  in.expected_version_}
                    };
                    auto doc = co_await request("/service/transfer/rename", body);
                    co_return decode(doc);
                }

                auto manage(const tx::TaskManagementRequest& in)
                    -> cobalt::task<tx::TaskManagementResults>
                {
                    json::object body{
                        {"action", tx::actionName(in.action_)}
                    };
                    auto& tasks = body["tasks"].emplace_array();
                    for (const auto& ref : in.tasks_)
                        tasks.emplace_back(json::object{
                            {    "taskId",          ref.id_},
                            {"instanceId", ref.instance_id_}
                        });
                    auto doc = co_await request("/service/transfer/manage", body);
                    tx::TaskManagementResults results;
                    for (const auto& value : doc.at("results").as_array())
                    {
                        auto& item = results.emplace_back();
                        item.task_.id_ = value.at("taskId").as_string();
                        item.task_.instance_id_ = value.at("instanceId").as_string();
                        const auto& name = value.at("result").as_string();
                        for (unsigned i = 1;
                             i <= static_cast<unsigned>(tx::TaskManagementResult::busy); ++i)
                        {
                            auto code = static_cast<tx::TaskManagementResult>(i);
                            if (name == tx::managementName(code))
                            {
                                item.result_ = code;
                                break;
                            }
                        }
                    }
                    co_return results;
                }

                auto preflight(const tx::TaskRequest& in, const std::string& id)
                    -> cobalt::task<tx::PreflightReport>
                {
                    const auto path = in.kind_ == tx::TaskKind::batch_upload
                                          ? "/service/transfer/preflight/upload"
                                          : "/service/transfer/preflight/extract";
                    auto body = encode(in);
                    if (in.compare_content_)
                        body["compareContent"] = true;
                    body.erase("taskId");
                    auto doc = co_await request(path, body, 200, false, id);
                    co_return decodeReport(doc.as_object());
                }
                auto call(TaskAction action, const tx::TaskRequest& in)
                    -> cobalt::task<tx::TaskList>
                {
                    tx::TaskList result;
                    if (action == TaskAction::verify)
                    {
                        json::object body{
                            {   "taskId",                  in.id_},
                            {"receiptId", tx::hex(in.receipt_id_)},
                            {     "host",                in.host_},
                            { "username",            in.username_},
                            {    "token",               in.token_}
                        };
                        writeOutbound(body, in, true);
                        auto doc = co_await request("/service/transfer/verify", body);
                        result.push_back(decode(doc));
                        co_return result;
                    }
                    if (action == TaskAction::list)
                    {
                        auto doc = co_await request("/service/transfer/list", {});
                        for (const auto& item : doc.at("tasks").as_array())
                            result.push_back(decode(item));
                    }
                    else
                    {
                        const bool start = action == TaskAction::start;
                        const auto path =
                            start ? (in.kind_ == tx::TaskKind::batch_upload
                                         ? "/service/transfer/upload"
                                         : "/service/transfer/extract")
                                  : (action == TaskAction::status ? "/service/transfer/status"
                                                                  : "/service/transfer/stop");
                        auto body = start ? encode(in)
                                          : json::object{
                                                {"taskId", in.id_}
                        };
                        if (start && in.limit_)
                            body["limitBytesPerSecond"] = *in.limit_;
                        const auto limited = in.kind_ == tx::TaskKind::batch_upload
                                                 ? "/service/transfer/limited/upload"
                                                 : "/service/transfer/limited/extract";
                        auto doc = co_await request(start && in.limit_ ? limited : path, body,
                                                    start ? 202 : 200);
                        result.push_back(decode(doc));
                    }
                    co_return result;
                }
        };
    } // namespace

    auto decodeTask(const boost::json::value& value) -> transfer::TaskSnapshot
    {
        return decode(value);
    }

    auto supportsArchiveDownload(const client::ClientOptions& options, const std::string& token,
                                 std::string_view method, std::string_view codec, int level,
                                 std::size_t tree_entries, std::size_t request_bytes, bool links)
        -> cobalt::task<bool>
    {
        Channel remote(options, token);
        json::value caps;
        try
        {
            caps = co_await remote.request("/service/capabilities", {});
        }
        catch (const TaskRefused&)
        {
            // A definitive rejection by the source is distinct from a transport failure.
            co_return false;
        }
        if (caps.at("version") != 1 || !caps.try_at("downloadArchive") ||
            caps.at("downloadArchive") != true)
            co_return false;
        if (links &&
            !linkwire::supports(caps.as_object().if_contains("archiveLinks"), false, method))
            co_return false;
        if (tree_entries &&
            !supportsTree(caps.as_object().if_contains("archiveTree"), tree_entries, request_bytes))
            co_return false;
        for (const auto& p : caps.at("download").as_array())
            if (std::string_view(p.at("method").as_string()) == method &&
                std::string_view(p.at("codec").as_string()) == codec &&
                p.at("minLevel").to_number<int>() <= level &&
                level <= p.at("maxLevel").to_number<int>())
                co_return true;
        co_return false;
    }

    auto taskChannel(const client::ClientOptions& options, const std::string& token)
        -> transfer::TaskChannel
    {
        return pro::make_proxy<transfer::TaskTransport, Channel>(options, token);
    }

    auto loginTaskPeer(const client::ClientOptions& options, const std::string& token,
                       const tx::TaskRequest& in, const std::string& password)
        -> cobalt::task<std::string>
    {
        std::string peer_token;
        json::value capabilities;
        if (!in.proxy_type_.empty() || in.hello_bytes_)
        {
            // As on the web, the server reaches the peer through its own SOCKS5 tunnel.
            Channel control(options, token);
            json::object data{
                {             "host",                                                        in.host_},
                {         "username",                                                    in.username_},
                {         "password",                                                        password},
                {"queryCapabilities", !in.java_compatible_ && !in.pull_port_ &&
 !in.verified_https_port_ && !in.peer_grpc_port_ &&
 in.receipt_id_.empty()                                         }
            };
            if (!in.proxy_type_.empty())
            {
                data["proxyType"] = in.proxy_type_;
                data["proxyHostName"] = in.proxy_host_;
                data["proxyPort"] = in.proxy_port_;
            }
            if (in.hello_bytes_)
                data["tlsHelloRecordBytes"] = *in.hello_bytes_;
            if (!in.proxy_username_.empty())
            {
                data["proxyUsername"] = in.proxy_username_;
                data["proxyPassword"] = in.proxy_password_;
            }
            auto reply = co_await control.request("/service/util/loginUploadPeer", data);
            if (!reply.try_at("loginStatus") || reply.at("loginStatus") != "success")
                throw std::runtime_error("Peer login through executor failed");
            peer_token = reply.at("Token").as_string();
            if (peer_token.empty() || peer_token.find_first_of("\r\n") != std::string::npos)
                throw std::runtime_error("Invalid peer login response");
            if (in.pull_port_ || in.verified_https_port_ || in.peer_grpc_port_ ||
                !in.receipt_id_.empty() || in.java_compatible_)
                co_return peer_token;
            if (auto p = reply.try_at("capabilities"))
                capabilities = *p;
        }
        else
        {
            client::ClientOptions peer;
            peer.server_ = "https://" + in.host_;
            peer.username_ = in.username_;
            peer.stop_ = options.stop_;
            peer.trust_ = options.trust_;
            peer_token = co_await login(peer, password);
            if (in.peer_protocol_ == tx::PeerProtocol::grpc || in.java_compatible_)
                co_return peer_token;
            Channel remote(peer, peer_token);
            capabilities = co_await remote.request("/service/capabilities", {}, 200, true);
        }
        if (capabilities.is_object() && capabilities.try_at("batchUploadArchive") &&
            capabilities.at("batchUploadArchive") == true)
        {
            for (const auto& p : capabilities.at("download").as_array())
                if (std::string_view(p.at("method").as_string()) == in.method_ &&
                    std::string_view(p.at("codec").as_string()) == in.codec_ &&
                    p.at("minLevel").to_number<int>() <= in.level_ &&
                    in.level_ <= p.at("maxLevel").to_number<int>())
                    co_return peer_token;
        }
        else if (tx::isJavaArchive(in.method_, in.codec_))
            co_return peer_token;
        throw std::invalid_argument("Archive format or level unsupported by receiving server");
    }
} // namespace netdisk::service::http
