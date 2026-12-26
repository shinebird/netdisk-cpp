#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <array>
#include <charconv>
#include <stdexcept>

#include <boost/asio/strand.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace
    {
        namespace tx = transfer;
        namespace cobalt = boost::cobalt;
        namespace wire = boost::beast::http;
        namespace json = boost::json;
        struct Peer final : tx::RemotePreflight
        {
                const client::ClientOptions& options_;
                const std::string& token_;
                utils::ssl::ClientTLS tls_;
                boost::urls::authority_view origin_;
                core::http::PoolKey pool_key_;
                cobalt::executor executor_;
                std::unique_ptr<TransferConnection> connection_;
                boost::beast::flat_buffer input_;
                Peer(const client::ClientOptions& options, const std::string& token)
                    : options_(options), token_(token), tls_(true, options.trust_),
                      origin_(boost::urls::parse_uri(options.server_).value().authority()),
                      pool_key_(makePoolKey(origin_, options.outbound_, options.trust_))
                {
                }
                void release(const wire::response_parser<wire::buffer_body>& parser)
                {
                    if (connection_ && parser.is_done() && parser.get().keep_alive() &&
                        !input_.size() && !options_.stop_.stop_requested())
                    {
                        core::http::ConnectionPool::put(executor_, pool_key_,
                                                        connection_->releaseStream());
                    }
                    connection_.reset();
                }
                auto send(bool source, const json::object& body,
                          wire::response_parser<wire::buffer_body>& parser, bool select = false,
                          std::string_view route = {}) -> cobalt::task<bool>
                {
                    if (!connection_)
                    {
                        executor_ = co_await cobalt::this_coro::executor;
                        if (auto pooled = core::http::ConnectionPool::take(executor_, pool_key_))
                        {
                            connection_ = std::make_unique<TransferConnection>(
                                executor_, std::move(pooled), origin_, options_.stop_);
                        }
                        else
                        {
                            connection_ = std::make_unique<TransferConnection>(
                                executor_, tls_, origin_, options_.stop_);
                            co_await connection_->connect(true, options_.outbound_);
                        }
                    }
                    wire::request<wire::string_body> req(
                        wire::verb::post,
                        !route.empty() ? route
                        : select       ? "/service/file/archive/preflight/select"
                        : source       ? "/service/file/archive/preflight/source"
                                       : "/service/file/archive/preflight/destination",
                        11);
                    req.set(wire::field::host, origin_.buffer());
                    req.set(wire::field::content_type, "application/json");
                    req.set("username", options_.username_);
                    req.set("Token", token_);
                    if (!session_id_.empty())
                        req.set("Netdisk-Preflight-Id", session_id_);
                    req.body() = json::serialize(body);
                    tx::accumulate(exchange_bytes_, req.body().size());
                    req.prepare_payload();
                    req.keep_alive(!source);
                    auto& socket = connection_->stream();
                    co_await wire::async_write(socket, req, cobalt::use_op);
                    if (source)
                        parser.body_limit(boost::none);
                    else
                        parser.body_limit(route.starts_with("/service/file/uploads/")
                                              ? 320U * 1024
                                              : tx::manifest_bytes);
                    co_await wire::async_read_header(socket, input_, parser, cobalt::use_op);
                    const auto& reply = parser.get();
                    if (reply.result() == wire::status::not_implemented ||
                        reply.result() == wire::status::not_found ||
                        reply.result() == wire::status::method_not_allowed)
                        co_return false;
                    if (reply.result() != wire::status::ok ||
                        reply[wire::field::content_type] !=
                            (source ? "application/x-ndjson" : "application/json") ||
                        reply.count(wire::field::content_encoding) ||
                        (source ? !reply.chunked() : !parser.content_length()))
                        throw std::runtime_error("Invalid HTTPS preflight response");
                    input_.reserve(65536);
                    co_return true;
                }
                auto probe(const tx::FileProbe& q) -> cobalt::task<tx::FileProbeReply> override
                {
                    wire::response_parser<wire::buffer_body> parser;
                    std::string path = "/service/file/uploads/delta/preflight";
                    json::object body;
                    if (q.action_ == "open")
                        body = {
                            { "fileName",                 q.name_},
                            {"directory",            q.directory_},
                            {"confirmed",            q.confirmed_},
                            { "fileSize", std::to_string(q.size_)}
                        };
                    else
                    {
                        path += "/signatures";
                        body = {
                            {"preflightId",           tx::hex(q.id_)},
                            { "firstBlock", std::to_string(q.first_)},
                            {     "action",                q.action_}
                        };
                    }
                    if (!co_await send(false, body, parser, false, path))
                        throw std::runtime_error("PEER_UNSUPPORTED");
                    auto source = core::http::fromHttpBody(connection_->stream(), input_, parser);
                    std::array<char, 16384> block;
                    std::string text;
                    while (auto n = co_await source(block))
                        text.append(block.data(), n);
                    release(parser);
                    tx::accumulate(exchange_bytes_, text.size());
                    auto value = json::parse(text);
                    auto& o = value.as_object();
                    tx::FileProbeReply r;
                    r.exists_ = o.at("exists").as_bool();
                    r.issue_ = o.at("issue").as_string();
                    if (r.issue_.empty())
                        r.id_ = tx::binary(o.at("preflightId").as_string(), 16);
                    auto read = [](const json::value& v)
                    {
                        std::string_view s = v.as_string();
                        std::uint64_t n{};
                        auto end = s.data() + s.size();
                        auto result = std::from_chars(s.data(), end, n);
                        if (result.ec != std::errc{} || result.ptr != end)
                            throw std::invalid_argument("Invalid byte count");
                        return n;
                    };
                    r.basis_ = read(o.at("basisSize"));
                    if (auto a = o.if_contains("availableBytes"))
                        r.available_ = read(*a);
                    auto& sig = o.at("signatures").as_string();
                    if (!sig.empty())
                        r.signatures_ = tx::binary(sig, sig.size() / 2);
                    co_return r;
                }
                auto exchange(std::string_view action, const tx::IncrementalFrame& frame)
                    -> cobalt::task<tx::IncrementalFrame> override
                {

                    wire::response_parser<wire::buffer_body> parser;
                    auto path = std::string(action.starts_with("resume/")
                                                ? "/service/file/archive/"
                                                : "/service/file/archive/incremental/") +
                                std::string(action);
                    auto body = encodeFrame(frame);
                    if (!co_await send(false, body, parser, false, path))
                        throw std::runtime_error("PEER_UNSUPPORTED");
                    auto source = core::http::fromHttpBody(connection_->stream(), input_, parser);
                    std::array<char, 16384> block;
                    std::string text;
                    while (auto n = co_await source(block))
                        text.append(block.data(), n);
                    release(parser);
                    tx::accumulate(exchange_bytes_, text.size());
                    auto result = decodeFrame(json::parse(text).as_object());
                    for (auto size : {frame.page_.size(), result.page_.size()})
                        tx::accumulate(encoded_pages_, ((size + 2) / 3) * 4);
                    co_return result;
                }
                auto scan(const tx::ArchiveRequest& selection, const tx::ManifestSink& sink)
                    -> cobalt::task<tx::PreflightReport> override
                {
                    json::object input{
                        {"method", selection.method_},
                        { "codec",  selection.codec_}
                    };
                    if (selection.level_)
                        input["level"] = *selection.level_;
                    if (selection.links_ != utils::compression::ArchiveLinks::off)
                        input["preserveLinks"] = true;
                    auto paths = json::value_from(selection.paths_);
                    if (selection.base_path_)
                        input["tree"] = json::object{
                            {"basePath", *selection.base_path_},
                            {   "paths",      std::move(paths)}
                        };
                    else
                        input["paths"] = std::move(paths);
                    json::object body{
                        {      "selection",        std::move(input)},
                        {"includeManifest", static_cast<bool>(sink)}
                    };
                    wire::response_parser<wire::buffer_body> parser;
                    if (content_)
                        body["compareContent"] = true;
                    if (!(co_await send(true, body, parser)))
                        co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
                    auto source = core::http::fromHttpBody(connection_->stream(), input_, parser);
                    std::optional<tx::PreflightReport> result;
                    std::array<char, 16384> block;
                    std::string text;
                    while (auto n = co_await source(block))
                    {
                        text.append(block.data(), n);
                        for (;;)
                        {
                            auto pos = text.find('\n');
                            if (result && !text.empty())
                                throw std::runtime_error("Unexpected data after summary");
                            if (std::min(pos, text.size()) > tx::manifest_bytes)
                                throw std::runtime_error("Manifest too large");
                            if (pos == text.npos)
                                break;
                            auto line = json::parse(std::string_view(text).substr(0, pos));
                            text.erase(0, pos + 1);
                            auto& obj = line.as_object();

                            if (content_ && obj.at("contentVersion") != 1)
                                throw std::runtime_error("Unsupported content comparison");
                            if (!batch_token_.empty())
                            {
                                if (!obj.at("digestBatch").as_bool() ||
                                    std::string(obj.at("batchToken").as_string()) != batch_token_ ||
                                    obj.contains("summary") || obj.contains("entries"))
                                    throw std::runtime_error("Invalid digest batch");
                                auto values = decodeDigests(obj.at("digests").as_array());
                                co_await receive_digests_(values);
                                batch_token_.clear();
                            }
                            else if (obj.contains("digestBatch") || obj.contains("digests"))
                                throw std::runtime_error("Unexpected digest batch");
                            else if (auto* summary = obj.if_contains("summary"))
                            {
                                if (obj.contains("entries"))
                                    throw std::runtime_error("Invalid summary");
                                result = decodeReport(summary->as_object());
                            }
                            else if (sink)
                            {
                                auto entries = decodeEntries(obj.at("entries").as_array());
                                if (!entries.empty())
                                {
                                    co_await sink(entries);
                                    if (content_)
                                    {
                                        batch_token_ = obj.at("batchToken").as_string();
                                        (void)tx::binary(batch_token_, 16);
                                        Peer control(options_, token_);
                                        json::object select{
                                            {"preflightId",                 session_id_},
                                            { "batchToken",                batch_token_},
                                            {    "indexes", json::value_from(selected_)}
                                        };
                                        wire::response_parser<wire::buffer_body> ack;
                                        if (!(co_await control.send(false, select, ack, true)))
                                            throw std::runtime_error("Selection rejected");
                                        auto response = core::http::fromHttpBody(
                                            control.connection_->stream(), control.input_, ack);
                                        std::string data;
                                        while (auto m = co_await response(block))
                                            data.append(block.data(), m);
                                        control.release(ack);
                                        auto status = decodeProgress(json::parse(data).as_object());
                                        if (status.id_ != session_id_ ||
                                            status.content_version_ != 1)
                                            throw std::runtime_error("Invalid selection response");
                                    }
                                }
                            }
                        }
                    }
                    if (!text.empty() || !result)
                        throw std::runtime_error("Missing preflight summary");
                    co_return std::move(*result);
                }
                auto inspect(const tx::DestinationCheck& check, const tx::Manifest& entries)
                    -> cobalt::task<tx::PreflightReport> override
                {
                    using Policy = utils::compression::ArchiveConflictPolicy;
                    const auto directory = skipwire::directory(check.conflict_);
                    const bool overwrite = check.conflict_ == Policy::overwrite;
                    json::object body{
                        {  directory,           check.directory_},
                        {   "method",              check.method_},
                        {    "codec",               check.codec_},
                        {    "links", tx::linkMode(check.links_)},
                        {"confirmed",                  overwrite},
                        {  "entries",     encodeEntries(entries)}
                    };
                    if (check.level_)
                        body["level"] = *check.level_;
                    wire::response_parser<wire::buffer_body> parser;
                    if (content_)
                    {
                        if (batch_token_.empty())
                            body["contentMode"] = "probe";
                        else
                            body = json::object{
                                {"contentMode",             "compare"},
                                { "batchToken",          batch_token_},
                                {    "digests", encodeDigests(reply_)}
                            };
                    }
                    if (!(co_await send(false, body, parser)))
                        co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
                    std::string text;
                    {
                        auto source =
                            core::http::fromHttpBody(connection_->stream(), input_, parser);
                        std::array<char, 16384> block;
                        while (auto n = co_await source(block))
                            text.append(block.data(), n);
                    }
                    release(parser);
                    co_return decodeReport(json::parse(text).as_object());
                }
        };
    } // namespace
    auto preflightControl(const client::ClientOptions& options, const std::string& token,
                          std::string_view action, const std::string& value)
        -> cobalt::task<std::optional<tx::PreflightProgress>>
    {
        auto ex = co_await cobalt::this_coro::executor;
        auto origin = boost::urls::parse_uri(options.server_).value().authority();
        std::stop_source stop;
        std::stop_callback cancel(options.stop_, [&] { stop.request_stop(); });
        boost::asio::steady_timer timeout(ex, std::chrono::seconds(3));
        timeout.async_wait(
            [stop](boost::system::error_code ec) mutable
            {
                if (!ec)
                    stop.request_stop();
            });
        const auto pool_key = makePoolKey(origin, options.outbound_, options.trust_);
        auto pooled = core::http::ConnectionPool::take(ex, pool_key);
        const bool reused = pooled != nullptr;
        utils::ssl::ClientTLS tls(true, options.trust_);
        TransferConnection connection =
            reused ? TransferConnection(ex, std::move(pooled), origin, stop.get_token())
                   : TransferConnection(ex, tls, origin, stop.get_token());
        if (!reused)
            co_await connection.connect(true, options.outbound_);
        std::string path = "/service/file/archive/preflight/";
        path += action;
        wire::request<wire::string_body> req(wire::verb::post, path, 11);
        req.set(wire::field::host, origin.buffer());
        req.set(wire::field::content_type, "application/json");
        req.set("username", options.username_);
        req.set("Token", token);
        req.body() = json::serialize(json::object{
            {action == "open" ? "kind" : "preflightId", value}
        });
        req.prepare_payload();
        req.keep_alive(true);
        auto& socket = connection.stream();
        co_await wire::async_write(socket, req, cobalt::use_op);
        boost::beast::flat_buffer buffer;
        wire::response_parser<wire::string_body> parser;
        parser.body_limit(16384);
        co_await wire::async_read(socket, buffer, parser, cobalt::use_op);
        auto& response = parser.get();
        if (response.keep_alive() && !buffer.size() && !stop.stop_requested())
            core::http::ConnectionPool::put(ex, pool_key, connection.releaseStream());
        auto code = response.result_int();
        if (action == "open" && (code == 404 || code == 405 || code == 501))
            co_return std::nullopt;
        if (code != 200 || response[wire::field::content_type] != "application/json")
            throw std::runtime_error("Preflight control failed");
        co_return decodeProgress(json::parse(response.body()).as_object());
    }
    auto preflightClient(const client::ClientOptions& options, const std::string& token)
        -> std::unique_ptr<transfer::RemotePreflight>
    {
        return std::make_unique<Peer>(options, token);
    }
} // namespace netdisk::service::http
