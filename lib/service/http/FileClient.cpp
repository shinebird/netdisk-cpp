#include "netdisk-cpp/service/http/FileClient.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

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
        namespace wire = boost::beast::http;
        namespace cobalt = boost::cobalt;
        namespace json = boost::json;

        template <class T> auto number(const json::value& value) -> T
        {
            const auto& text = value.as_string();
            if constexpr (std::same_as<T, std::uint64_t>)
            {
                const auto parsed = utils::string::parseUint64({text.data(), text.size()});
                if (!parsed)
                    throw std::runtime_error("Invalid file metadata");
                return *parsed;
            }
            const auto* end = text.data() + text.size();
            T result{};
            const auto [ptr, error] = std::from_chars(text.data(), end, result);
            if (error != std::errc{} || ptr != end)
                throw std::runtime_error("Invalid file metadata");
            return result;
        }

        auto decode(const json::object& object) -> files::FileInfo
        {
            files::FileInfo file;
            file.file_name_ = object.at("fileName").as_string();
            file.absolute_path_ = object.at("absolutePath").as_string();
            file.is_directory_ = object.at("isDirectory").as_bool();
            if (const auto& size = object.at("fileSize"); !size.is_null())
                file.file_size_ = number<std::uint64_t>(size);
            file.last_modified_ms_ = number<std::int64_t>(object.at("lastModifiedMs"));
            if (file.absolute_path_.empty() || file.absolute_path_.contains('\0') ||
                file.file_name_.contains('\0'))
                throw std::runtime_error("Invalid file metadata");
            if (auto* info = object.if_contains("linkInfo"))
            {
                auto& links = file.link_info_.emplace();
                links.kind_ = utils::filesystem::parseEntryKind(info->at("kind").as_string());
                if (auto* count = info->as_object().if_contains("hardLinkCount"))
                    links.hard_link_count_ = number<std::uint64_t>(*count);
                if (auto* target = info->as_object().if_contains("target"))
                    links.target_ = std::string(target->as_string());
            }
            return file;
        }

        void checkStatus(wire::status status)
        {
            using enum wire::status;
            switch (status)
            {
            case ok:
                return;
            case unauthorized:
                throw std::runtime_error("Login expired");
            case forbidden:
                throw std::runtime_error("Permission denied");
            case bad_request:
                throw std::runtime_error("Invalid remote path");
            case not_found:
                throw std::runtime_error("Remote path or query endpoint not found");
            case precondition_failed:
                throw std::runtime_error("Unsupported file type");
            case payload_too_large:
                throw std::runtime_error("File query limit exceeded");
            case service_unavailable:
                throw std::runtime_error("File service busy or unavailable");
            default:
                throw std::runtime_error("File query failed with HTTP status " +
                                         std::to_string(static_cast<unsigned>(status)));
            }
        }

        struct Peer
        {
                cobalt::executor executor_;
                utils::ssl::ClientTLS tls_;
                boost::urls::authority_view origin_;
                core::http::PoolKey pool_key_;
                std::stop_token stop_;
                std::unique_ptr<TransferConnection> connection_;
                boost::beast::flat_buffer input_;
                std::optional<wire::response_parser<wire::buffer_body>> parser_;

                Peer(const cobalt::executor& executor, const client::ClientOptions& options,
                     std::stop_token stop)
                    : executor_(executor), tls_(true, options.trust_),
                      origin_(boost::urls::parse_uri(options.server_).value().authority()),
                      pool_key_(makePoolKey(origin_, options.outbound_, options.trust_)),
                      stop_(stop)
                {
                }

                void release()
                {
                    if (connection_ && parser_ && parser_->is_done() &&
                        parser_->get().keep_alive() && !input_.size() && !stop_.stop_requested())
                    {
                        core::http::ConnectionPool::put(executor_, pool_key_,
                                                        connection_->releaseStream());
                    }
                    connection_.reset();
                }

                auto open(const client::ClientOptions& options, const std::string& token,
                          const std::string& path, bool list, bool inspect,
                          const std::string* compare, const files::SearchOptions* search = nullptr)
                    -> cobalt::task<core::http::StreamSource>
                {
                    wire::request<wire::string_body> request(wire::verb::post,
                                                             search ? "/service/file/search"
                                                             : list ? "/service/file/list"
                                                                    : "/service/file/info",
                                                             11);
                    request.set(wire::field::host, origin_.buffer());
                    request.set(wire::field::content_type, "application/json");
                    request.set("username", options.username_);
                    request.set("Token", token);
                    request.keep_alive(true);
                    json::object body{
                        {"path", path}
                    };
                    if (inspect)
                        body["inspectLinks"] = true;
                    if (compare)
                        body["sameFileAs"] = *compare;
                    if (search)
                    {
                        body["name"] = search->name_;
                        body["type"] = files::searchType(search->type_);
                        body["caseSensitive"] = search->case_sensitive_;
                        body["recursive"] = search->recursive_;
                        body["maxDepth"] = search->max_depth_;
                        body["limit"] = search->limit_;
                    }
                    request.body() = json::serialize(body);
                    request.prepare_payload();
                    for (bool retry = true;; retry = false)
                    {
                        auto pooled = core::http::ConnectionPool::take(executor_, pool_key_);
                        const bool reused = pooled != nullptr;
                        connection_ = reused ? std::make_unique<TransferConnection>(
                                                   executor_, std::move(pooled), origin_, stop_)
                                             : std::make_unique<TransferConnection>(executor_, tls_,
                                                                                    origin_, stop_);
                        input_.consume(input_.size());
                        parser_.emplace();
                        if (list)
                            parser_->body_limit(boost::none);
                        else
                            parser_->body_limit(files::max_bytes);
                        try
                        {
                            if (!reused)
                                co_await connection_->connect(true, options.outbound_);
                            auto& socket = connection_->stream();
                            co_await wire::async_write(socket, request, cobalt::use_op);
                            co_await wire::async_read_header(socket, input_, *parser_,
                                                             cobalt::use_op);
                            const auto& response = parser_->get();
                            checkStatus(response.result());
                            const auto type = list ? "application/x-ndjson" : "application/json";
                            if (response.count(wire::field::content_type) != 1 ||
                                response[wire::field::content_type] != type ||
                                response.count(wire::field::content_encoding) ||
                                response.count(wire::field::content_range) ||
                                (list && !response.chunked()) ||
                                (!list && !parser_->content_length()))
                                throw std::runtime_error("Invalid file query response");
                            input_.reserve(64U * 1024U);
                            co_return core::http::fromHttpBody(socket, input_, *parser_);
                        }
                        catch (const boost::system::system_error& error)
                        {
                            connection_.reset();
                            if (retry && reused && !parser_->got_some() && !input_.size() &&
                                idleDisconnect(error.code()) && !stop_.stop_requested())
                                continue;
                            throw;
                        }
                    }
                }
        };
    } // namespace

    static auto requireLinks(const client::ClientOptions& options, const std::string& token,
                             bool compare) -> cobalt::task<void>
    {
        auto ex = co_await cobalt::this_coro::executor;
        std::stop_source stop;
        std::stop_callback cancel(options.stop_, [&] { stop.request_stop(); });
        boost::asio::steady_timer timer(ex, std::chrono::seconds(60));
        timer.async_wait(
            [stop](boost::system::error_code ec) mutable
            {
                if (!ec)
                    stop.request_stop();
            });
        Peer peer(ex, options, stop.get_token());
        wire::request<wire::empty_body> request(wire::verb::get, "/service/capabilities", 11);
        request.set(wire::field::host, peer.origin_.buffer());
        request.set("username", options.username_);
        request.set("Token", token);
        request.keep_alive(true);
        for (bool retry = true;; retry = false)
        {
            auto pooled = core::http::ConnectionPool::take(ex, peer.pool_key_);
            const bool reused = pooled != nullptr;
            peer.connection_ = reused ? std::make_unique<TransferConnection>(
                                            ex, std::move(pooled), peer.origin_, stop.get_token())
                                      : std::make_unique<TransferConnection>(
                                            ex, peer.tls_, peer.origin_, stop.get_token());
            peer.input_.consume(peer.input_.size());
            wire::response_parser<wire::string_body> response;
            response.body_limit(files::max_bytes);
            try
            {
                if (!reused)
                    co_await peer.connection_->connect(true, options.outbound_);
                auto& socket = peer.connection_->stream();
                co_await wire::async_write(socket, request, cobalt::use_op);
                co_await wire::async_read(socket, peer.input_, response, cobalt::use_op);
                if (response.get().keep_alive() && !peer.input_.size() && !stop.stop_requested())
                {
                    core::http::ConnectionPool::put(ex, peer.pool_key_,
                                                    peer.connection_->releaseStream());
                }
                peer.connection_.reset();
                if (response.get().result() != wire::status::not_found)
                {
                    checkStatus(response.get().result());
                    auto doc = json::parse(response.get().body());
                    auto* value = doc.as_object().if_contains("fileLinks");
                    if (value && value->is_object() && value->at("version") == 1 &&
                        value->at("inspect") == true && (!compare || value->at("compare") == true))
                        co_return;
                }
                throw std::runtime_error("Server does not support link inspection or comparison");
            }
            catch (const boost::system::system_error& error)
            {
                peer.connection_.reset();
                if (retry && reused && !response.got_some() && !peer.input_.size() &&
                    idleDisconnect(error.code()) && !stop.stop_requested())
                    continue;
                throw;
            }
        }
    }

    static auto readFiles(const client::ClientOptions& options, const std::string& token,
                          const std::string& path, const client::FileConsumer& consume,
                          const files::SearchOptions* search, const client::SearchObserver* observe,
                          bool inspect) -> cobalt::task<files::SearchProgress>
    {
        if (inspect)
            co_await requireLinks(options, token, false);
        Peer peer(co_await cobalt::this_coro::executor, options, options.stop_);
        auto source = co_await peer.open(options, token, path, true, inspect, nullptr, search);
        files::SearchProgress progress;
        std::array<char, 64 * 1024> buffer;
        std::string line;
        std::vector<files::FileInfo> batch;
        std::uint64_t count{};
        bool ended = false;
        // Network reads and HTTP chunks need not coincide with JSON record boundaries.
        while (auto n = co_await source(buffer))
        {
            std::string_view input(buffer.data(), n);
            while (!input.empty())
            {
                if (options.stop_.stop_requested())
                    throw std::runtime_error("Query cancelled");
                if (ended)
                    throw std::runtime_error("Trailing data after file listing");
                const auto length = input.find('\n');
                const auto part = input.substr(0, length);
                if (part.size() >= files::max_bytes - line.size())
                    throw std::runtime_error("Oversized listing record");
                line.append(part);
                if (length == input.npos)
                    break;
                input.remove_prefix(length + 1);
                const auto record = json::parse(line);
                const auto& object = record.as_object();
                line.clear();
                if (search && object.at("type").as_string() != "file")
                {
                    files::SearchProgress next{number<std::uint64_t>(object.at("scanned")),
                                               number<std::uint64_t>(object.at("matched")),
                                               number<std::uint64_t>(object.at("skipped")),
                                               {}};
                    if (object.at("type").as_string() == "end")
                    {
                        using enum files::SearchEnd;
                        for (auto reason : {completed, result_limit, scan_limit, depth_limit})
                            if (object.at("reason").as_string() == files::searchReason(reason))
                                next.end_ = reason;
                        if (!next.end_ ||
                            object.at("truncated").as_bool() != (*next.end_ != completed))
                            throw std::runtime_error("Invalid search summary");
                        ended = true;
                    }
                    else if (object.at("type").as_string() != "progress")
                        throw std::runtime_error("Unknown search record");
                    files::checkProgress(next, progress, count, search->limit_);
                    progress = next;
                    if (!ended && observe && *observe)
                        (*observe)(progress);
                    continue;
                }
                if (const auto* end = object.if_contains("end"); !search && end)
                {
                    if (!end->as_bool() || object.size() != 2 ||
                        number<std::uint64_t>(object.at("count")) != count)
                        throw std::runtime_error("Invalid file listing terminator");
                    ended = true;
                    continue;
                }
                if (search && count >= search->limit_)
                    throw std::runtime_error("Too many search results");
                batch.push_back(decode(search ? object.at("file").as_object() : object));
                files::validateLinks(batch.back(), inspect);
                ++count;
                if (batch.size() == files::max_files)
                {
                    co_await consume(batch);
                    batch.clear();
                }
            }
            if (!batch.empty())
            {
                co_await consume(batch);
                batch.clear();
            }
        }
        if (!ended || !peer.parser_ || !peer.parser_->is_done())
            throw std::runtime_error("Incomplete file listing");
        peer.release();
        co_return progress;
    }

    auto listFiles(const client::ClientOptions& options, const std::string& token,
                   const std::string& path, const client::FileConsumer& consume, bool inspect)
        -> cobalt::task<void>
    {
        co_await readFiles(options, token, path, consume, nullptr, nullptr, inspect);
    }

    auto searchFiles(const client::ClientOptions& options, const std::string& token,
                     const files::SearchOptions& query, const client::FileConsumer& consume,
                     const client::SearchObserver& observe) -> cobalt::task<files::SearchProgress>
    {
        co_return co_await readFiles(options, token, query.path_, consume, &query, &observe,
                                     query.inspect_links_);
    }

    auto fileInfo(const client::ClientOptions& options, const std::string& token,
                  const std::string& path, const files::QueryOptions& query)
        -> cobalt::task<files::FileDetails>
    {
        if (query.inspect_links_)
            co_await requireLinks(options, token, query.same_file_as_.has_value());
        const auto ex = co_await cobalt::this_coro::executor;
        std::stop_source stop;
        std::stop_callback cancel(options.stop_, [&] { stop.request_stop(); });
        boost::asio::steady_timer timer(ex, std::chrono::seconds(60));
        timer.async_wait(
            [stop](boost::system::error_code ec) mutable
            {
                if (!ec)
                    stop.request_stop();
            });
        Peer peer(ex, options, stop.get_token());
        auto source = co_await peer.open(options, token, path, false, query.inspect_links_,
                                         query.same_file_as_ ? &*query.same_file_as_ : nullptr);
        std::string body;
        std::array<char, 16384> block;
        while (auto n = co_await source(block))
            body.append(block.data(), n);
        peer.release();
        const auto result = json::parse(body);
        const auto& object = result.as_object();
        files::FileDetails details{decode(object), object.at("isRegularFile").as_bool()};
        files::validateLinks(details.file_, query.inspect_links_, details.is_regular_file_);
        if (auto* same = object.if_contains("sameFile"))
            details.same_file_ = same->as_bool();
        if (details.same_file_.has_value() != query.same_file_as_.has_value() ||
            (details.same_file_ && !details.is_regular_file_))
            throw std::runtime_error("Invalid file comparison");
        co_return details;
    }
} // namespace netdisk::service::http
