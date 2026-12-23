#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <array>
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
                std::unique_ptr<TransferConnection> connection_;
                boost::beast::flat_buffer input_;
                Peer(const client::ClientOptions& options, const std::string& token)
                    : options_(options), token_(token), tls_(true, options.trust_),
                      origin_(boost::urls::parse_uri(options.server_).value().authority())
                {
                }
                auto send(bool source, const json::object& body,
                          wire::response_parser<wire::buffer_body>& parser) -> cobalt::task<bool>
                {
                    if (!connection_)
                    {
                        auto ex = co_await cobalt::this_coro::executor;
                        connection_ =
                            std::make_unique<TransferConnection>(ex, tls_, origin_, options_.stop_);
                        co_await connection_->connect(true, {});
                    }
                    wire::request<wire::string_body> req(
                        wire::verb::post,
                        source ? "/service/file/archive/preflight/source"
                               : "/service/file/archive/preflight/destination",
                        11);
                    req.set(wire::field::host, origin_.buffer());
                    req.set(wire::field::content_type, "application/json");
                    req.set("username", options_.username_);
                    req.set("Token", token_);
                    if (source && !session_id_.empty())
                        req.set("Netdisk-Preflight-Id", session_id_);
                    req.body() = json::serialize(body);
                    req.prepare_payload();
                    req.keep_alive(!source);
                    auto& socket = connection_->stream();
                    co_await wire::async_write(socket, req, cobalt::use_op);
                    if (source)
                        parser.body_limit(boost::none);
                    else
                        parser.body_limit(tx::manifest_bytes);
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
                            if (auto* summary = obj.if_contains("summary"))
                            {
                                if (obj.contains("entries"))
                                    throw std::runtime_error("Invalid summary");
                                result = decodeReport(summary->as_object());
                            }
                            else if (sink)
                            {
                                auto entries = decodeEntries(obj.at("entries").as_array());
                                if (!entries.empty())
                                    co_await sink(entries);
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
                    const auto* directory =
                        check.conflict_ == Policy::skip ? "skipExistingDirectory" : "directory";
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
                    if (!parser.get().keep_alive())
                        connection_.reset();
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
        utils::ssl::ClientTLS tls(true, options.trust_);
        TransferConnection connection(ex, tls, origin, stop.get_token());
        co_await connection.connect(true, {});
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
        req.keep_alive(false);
        auto& socket = connection.stream();
        co_await wire::async_write(socket, req, cobalt::use_op);
        boost::beast::flat_buffer buffer;
        wire::response_parser<wire::string_body> parser;
        parser.body_limit(16384);
        co_await wire::async_read(socket, buffer, parser, cobalt::use_op);
        auto& response = parser.get();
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
