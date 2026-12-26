#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/generic/integrity/IntegrityTransport.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/Integrity.hpp"

#include <array>

#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace ig = integrity;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;
    namespace wire = boost::beast::http;
    auto integrityExchange(const ig::Endpoint& remote, ig::Call& call) -> cobalt::task<void>
    {
        using A = ig::Action;
        namespace codec = integrity_wire;
        auto& options = remote.options_;
        auto action = call.action_;
        bool stream = call.receive_ != nullptr;
        bool caps = action == A::capabilities;
        auto ex = co_await cobalt::this_coro::executor;
        auto origin = boost::urls::parse_uri(options.server_).value().authority();
        utils::ssl::ClientTLS tls(true, options.trust_);
        std::stop_source local;
        std::stop_callback interrupt(options.stop_, [&] { local.request_stop(); });
        boost::asio::steady_timer timer(ex);
        if (!stream && action != A::run)
        {
            timer.expires_after(std::chrono::seconds(action == A::cancel ? 5 : 60));
            timer.async_wait(
                [s = local](auto ec) mutable
                {
                    if (!ec)
                        s.request_stop();
                });
        }
        const auto pool_key = makePoolKey(origin, options.outbound_, options.trust_);
        const char* path = "/service/capabilities";
        json::object body;
        switch (action)
        {
        case A::capabilities:
            break;
        case A::open:
            path = "/service/file/verify/open";
            break;
        case A::run:
            path = "/service/file/verify/run";
            body = codec::request(*call.request_, call.partner_);
            break;
        case A::status:
            path = "/service/file/verify/status";
            break;
        case A::cancel:
            path = "/service/file/verify/cancel";
            break;
        case A::scan:
            path = "/service/file/verify/scan";
            body["root"] = call.root_;
            break;
        case A::digests:
            path = "/service/file/verify/digests";
            body["manifestToken"] = call.select_->token_;
            body["selectedEntries"] = transfer::hex(call.select_->bits_);
            break;
        }
        if (!call.id_.empty())
            body["verificationId"] = call.id_;
        wire::request<wire::string_body> request(caps ? wire::verb::get : wire::verb::post, path,
                                                 11);
        request.set(wire::field::host, origin.buffer());
        request.set("username", options.username_);
        request.set("Token", remote.token_);
        request.keep_alive(true);
        if (!caps)
        {
            request.set(wire::field::content_type, "application/json");
            request.body() = json::serialize(body);
            request.prepare_payload();
        }
        if (action == A::digests)
            co_await remote.charge(true, request.body().size());
        std::string text;
        for (bool retry = true;; retry = false)
        {
            auto pooled = core::http::ConnectionPool::take(ex, pool_key);
            const bool reused = pooled != nullptr;
            TransferConnection connection =
                reused ? TransferConnection(ex, std::move(pooled), origin, local.get_token())
                       : TransferConnection(ex, tls, origin, local.get_token());
            boost::beast::flat_buffer input;
            wire::response_parser<wire::buffer_body> parser;
            if (stream)
                parser.body_limit(boost::none);
            else
                parser.body_limit(1024 * 1024);
            try
            {
                if (!reused)
                    co_await connection.connect(true, options.outbound_);
                auto& socket = connection.stream();
                co_await wire::async_write(socket, request, cobalt::use_op);
                co_await wire::async_read_header(socket, input, parser, cobalt::use_op);
                auto& response = parser.get();
                if (response.result_int() != 200)
                    throw std::runtime_error("Integrity HTTPS request failed (HTTP " +
                                             std::to_string(response.result_int()) + ")");
                ig::require(
                    !response.count(wire::field::content_encoding) &&
                    (!stream || (response.chunked() &&
                                 response[wire::field::content_type] == "application/x-ndjson")));
                input.reserve(65536);
                auto source = core::http::fromHttpBody(socket, input, parser);
                std::array<char, 16384> block;
                text.clear();
                while (auto n = co_await source(block))
                {
                    text.append(block.data(), n);
                    if (!stream)
                        continue;
                    co_await remote.charge(false, n);
                    std::size_t begin = 0;
                    for (;;)
                    {
                        auto end = text.find('\n', begin);
                        if (end == text.npos)
                            break;
                        ig::require(end - begin < ig::batch_bytes);
                        auto batch = codec::batch(
                            json::parse(std::string_view(text).substr(begin, end - begin))
                                .as_object());
                        ig::require(batch.id_ == call.id_);
                        co_await (*call.receive_)(batch);
                        begin = end + 1;
                    }
                    text.erase(0, begin);
                    ig::require(text.size() < ig::batch_bytes);
                }
                ig::require(parser.is_done());
                if (response.keep_alive() && !input.size() && !local.stop_requested())
                    core::http::ConnectionPool::put(ex, pool_key, connection.releaseStream());
                if (stream)
                {
                    ig::require(text.empty());
                    co_return;
                }
                break;
            }
            catch (const boost::system::system_error& error)
            {
                if (retry && reused && caps && !parser.got_some() && !input.size() &&
                    idleDisconnect(error.code()) && !local.stop_requested())
                    continue;
                throw;
            }
        }
        auto value = json::parse(text);
        auto& obj = value.as_object();
        if (caps)
        {
            auto* cap = obj.if_contains("integrityVerification");
            if (!cap || cap->at("version") != 1 || cap->at("algorithm") != "sha256" ||
                cap->at("file") != true || cap->at("directory") != true || cap->at("links") != true)
                throw std::runtime_error("PEER_UNSUPPORTED: integrity verification");
        }
        else if (action == A::run)
            call.report_ = codec::report(obj);
        else
            call.progress_ = codec::progress(obj);
    }
} // namespace netdisk::service::http
