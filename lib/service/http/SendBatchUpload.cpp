#include "netdisk-cpp/service/http/SendBatchUpload.hpp"
#include "ArchiveName.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/Worker.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace
    {
        namespace asio = boost::asio;
        namespace beast = boost::beast;
        namespace http = beast::http;
        namespace http_detail = core::http::detail;
        namespace cobalt = boost::cobalt;
        namespace json = boost::json;
        namespace fs = std::filesystem;
        namespace archive = utils::compression;
        using tcp = asio::ip::tcp;
        using TLS = utils::ssl::ClientTLS;

        void identify(http::fields& fields, const BatchUploadRequest& input)
        {
            fields.set(http::field::host, input.host_);
            fields.set("username", input.username_);
            fields.set("Token", input.token_);
        }
        auto capabilities(TransferConnection& peer, const BatchUploadRequest& input)
            -> cobalt::task<bool>
        {
            http::request<http::empty_body> request(http::verb::get, "/service/capabilities", 11);
            identify(request, input);
            co_await http::async_write(peer.stream(), request, cobalt::use_op);
            beast::flat_buffer buffer;
            http::response_parser<http::string_body> response;
            response.body_limit(131072);
            co_await http::async_read(peer.stream(), buffer, response, cobalt::use_op);
            auto code = response.get().result_int();
            if (code == 401 || code == 403)
                throw std::runtime_error("HTTP " + std::to_string(code));
            if (code != 200)
                co_return false;
            boost::system::error_code ec;
            auto document = json::parse(response.get().body(), ec);
            if (ec || !document.is_object())
                co_return false;
            auto supported = document.try_at("batchUploadArchive");
            if (!supported || *supported != true)
                co_return false;
            auto profiles = document.try_at("download");
            if (profiles && profiles->is_array())
                for (const auto& profile : profiles->as_array())
                {
                    if (std::string_view(profile.at("method").as_string()) ==
                            input.profile_->method_ &&
                        std::string_view(profile.at("codec").as_string()) ==
                            input.profile_->codec_ &&
                        profile.at("minLevel").as_int64() <= input.level_ &&
                        profile.at("maxLevel").as_int64() >= input.level_)
                        co_return true;
                }
            throw archive::InvalidArchive("Unsupported archive");
        }
        auto prepare(const BatchUploadRequest& input, TransferSession& session)
        {
            std::vector<archive::ArchiveInput> files;
            std::map<fs::path, fs::path, decltype(&archiveNameLess)> names(&archiveNameLess);
            std::int64_t count{};
            auto check = [&]
            {
                if (session.stop_.stop_requested())
                    throw std::runtime_error("Stopped");
            };
            for (const auto& path : input.paths_)
            {
                check();
                auto source = fs::canonical(path);
                auto name = source.filename();
                if (name.empty())
                    name = "root";
                auto [it, added] = names.emplace(name, source);
                if (!added)
                {
                    if (!fs::equivalent(it->second, source))
                        throw std::runtime_error("Conflicting top-level archive names");
                    continue;
                }
                files.push_back({.source_ = source, .entry_name_ = name});
                if (fs::is_regular_file(source))
                {
                    ++count;
                    continue;
                }
                for (fs::recursive_directory_iterator entry(source), end; entry != end; ++entry)
                {
                    check();
                    if (entry->path() == archive::archiveTemporaryRoot())
                    {
                        entry.disable_recursion_pending();
                        continue;
                    }
                    if (fs::is_regular_file(entry->symlink_status()))
                        ++count;
                }
            }
            session.count_ = count;
            return files;
        }
        using Wire = beast::websocket::stream<TLS::Stream&>;
        auto message(Wire& ws) -> cobalt::task<json::value>
        {
            beast::flat_buffer buffer;
            co_await ws.async_read(buffer, cobalt::use_op);
            co_return json::parse(beast::buffers_to_string(buffer.data()));
        }
        struct ReceiptConnection
        {
                TransferConnection peer_;
                Wire ws_;
                ReceiptConnection(const cobalt::executor& executor, TLS& tls,
                                  const BatchUploadRequest& input, std::stop_token stop)
                    : peer_(executor, tls, boost::urls::parse_authority(input.host_).value(), stop),
                      ws_(peer_.stream())
                {
                    ws_.read_message_max(8192);
                }
                auto open(const BatchUploadRequest& input) -> cobalt::task<std::int64_t>
                {
                    co_await peer_.connect(true, input.proxy_);
                    ws_.set_option(beast::websocket::stream_base::decorator(
                        [username = input.username_,
                         token = input.token_](beast::websocket::request_type& request)
                        {
                            request.set("username", username);
                            request.set("Token", token);
                        }));
                    co_await ws_.async_handshake(
                        input.host_, "/webSocket/batchUploadFiles/websocket", cobalt::use_op);
                    auto greeting = co_await message(ws_);
                    co_return greeting.at("currentId").as_int64();
                }
        };
        auto observe(std::unique_ptr<ReceiptConnection> wire, std::int64_t id,
                     const BatchUploadRequest& input, TLS& tls, TransferSession& session,
                     std::stop_token stop) -> cobalt::task<void>
        {
            auto executor = co_await cobalt::this_coro::executor;
            while (!stop.stop_requested())
            {
                try
                {
                    if (!wire)
                    {
                        wire = std::make_unique<ReceiptConnection>(executor, tls, input, stop);
                        co_await wire->open(input);
                        auto command = json::serialize(json::object{
                            {"id", id}
                        });
                        co_await wire->ws_.async_write(asio::buffer(command), cobalt::use_op);
                    }
                    auto receipt = co_await message(wire->ws_);
                    if (receipt.at("remoteId") == id)
                        session.received_ = receipt.at("receivedId").as_int64();
                }
                catch (const std::exception&)
                {
                    wire.reset();
                }
                if (!wire && !stop.stop_requested())
                {
                    asio::steady_timer timer(executor, std::chrono::milliseconds(300));
                    co_await timer.async_wait(cobalt::use_op);
                }
            }
        }
    } // namespace
    auto loginUploadPeer(std::string host, std::string username, std::string password,
                         TransferProxy proxy, bool query_capabilities, core::http::Config& config)
        -> cobalt::task<std::string>
    {
        const auto executor = co_await cobalt::this_coro::executor;
        const auto authority = boost::urls::parse_authority(host);
        if (!authority || authority->has_userinfo() || authority->host().empty() ||
            username.find_first_of("\r\n") != std::string::npos)
            throw std::invalid_argument("Invalid peer");
        std::stop_source stop;
        asio::steady_timer deadline(executor, std::chrono::seconds(30));
        deadline.async_wait(
            [stop](boost::system::error_code error) mutable
            {
                if (!error)
                    stop.request_stop();
            });
        auto exchange = [&](http::request<http::string_body> request)
            -> cobalt::task<http::response<http::string_body>>
        {
            TransferConnection peer(executor, config.getClientTLS(), *authority, stop.get_token());
            co_await peer.connect(true, proxy);
            request.set(http::field::host, host);
            co_await http::async_write(peer.stream(), request, cobalt::use_op);
            beast::flat_buffer buffer;
            http::response_parser<http::string_body> parser;
            parser.body_limit(131072);
            co_await http::async_read(peer.stream(), buffer, parser, cobalt::use_op);
            co_return parser.release();
        };
        http::request<http::string_body> login(http::verb::post, "/login", 11);
        login.set(http::field::content_type, "application/json");
        login.body() = json::serialize(json::object{
            {"username", username},
            {"password", password}
        });
        login.prepare_payload();
        auto response = co_await exchange(std::move(login));
        json::object result{
            {"loginStatus", "fail"}
        };
        if (response.result() != http::status::ok)
            co_return json::serialize(result);
        boost::system::error_code parse_error;
        auto document = json::parse(response.body(), parse_error);
        const auto token = document.try_at("Token");
        const auto status = document.try_at("loginStatus");
        if (!status || *status != "success" || !token || !token->is_string() ||
            token->as_string().empty() ||
            token->as_string().find_first_of("\r\n") != json::string::npos)
            co_return json::serialize(result);
        result["loginStatus"] = "success";
        result["Token"] = *token;
        if (query_capabilities)
        {
            http::request<http::string_body> query(http::verb::get, "/service/capabilities", 11);
            query.set("username", username);
            query.set("Token", std::string_view(token->as_string()));
            response = co_await exchange(std::move(query));
            if (response.result() == http::status::unauthorized ||
                response.result() == http::status::forbidden)
                throw std::runtime_error("Peer denied capability request");
            if (response.result() == http::status::ok)
            {
                document = json::parse(response.body(), parse_error);
                if (!parse_error && document.is_object())
                    result["capabilities"] = std::move(document);
            }
        }
        co_return json::serialize(result);
    }

    auto sendBatchUpload(const BatchUploadRequest& input, core::http::Config& config,
                         std::shared_ptr<TransferSession> session) -> boost::cobalt::task<void>
    {
        auto executor = co_await cobalt::this_coro::executor;
        auto stop = session->stop_.get_token();
        auto signal = std::make_shared<asio::cancellation_signal>();
        {
            std::stop_callback cancel(
                stop,
                [=]
                {
                    asio::post(executor, [signal] { signal->emit(asio::cancellation_type::all); });
                });
            if (stop.stop_requested())
                co_return;
            co_await config.uploadSlots().async_receive(
                asio::bind_cancellation_slot(signal->slot(), cobalt::use_op));
        }
        boost::scope::scope_exit release(
            [&] { config.uploadSlots().try_send(boost::system::error_code{}, true); });
        if (stop.stop_requested())
            co_return;
        auto work = [&] { return prepare(input, *session); };
        auto files = co_await core::http::runOnWorker(config.uploadWorkers().get_executor(), work);
        auto& tls = config.getClientTLS();
        bool modern{};
        {
            TransferConnection probe(executor, tls,
                                     boost::urls::parse_authority(input.host_).value(), stop);
            co_await probe.connect(true, input.proxy_);
            modern = co_await capabilities(probe, input);
        }
        auto method = input.profile_->method_;
        if (!modern &&
            !(method == "tar" || method == "xz" || method == "zstd" || method == "gzip" ||
              method == "bzip2" || (method == "zip" && input.profile_->codec_ == "deflate")))
            throw archive::InvalidArchive("Unsupported archive");
        std::stop_source observe_stop;
        std::stop_callback stop_receipts(stop, [&] { observe_stop.request_stop(); });
        std::int64_t remote{};
        std::unique_ptr<ReceiptConnection> receipts;
        if (modern)
        {
            receipts =
                std::make_unique<ReceiptConnection>(executor, tls, input, observe_stop.get_token());
            try
            {
                remote = co_await receipts->open(input);
            }
            catch (const std::exception&)
            {
                receipts.reset();
            }
        }
        if (stop.stop_requested())
            co_return;
        const bool tar = method == "tar";
        const auto block = tar ? archive::TarBlockSize::large : archive::TarBlockSize::regular;
        const auto capacity = static_cast<std::size_t>(block);
        // Allow for the HTTP framing and TLS record overhead on the data connection only.
        const auto tls_output_size = tar ? capacity + http_detail::tls_output_overhead : 0;
        TransferConnection peer(executor, tls, boost::urls::parse_authority(input.host_).value(),
                                stop, tls_output_size);
        co_await peer.connect(true, input.proxy_);
        http::request<http::empty_body> request(http::verb::post, "/service/file/batchUploadFiles",
                                                11);
        identify(request, input);
        request.set("method", method);
        request.set("targetPath", input.destination_);
        if (remote > 0)
            request.set("remoteId", std::to_string(remote));
        request.set(http::field::content_type, "application/octet-stream");
        request.chunked(true);
        http::request_serializer<http::empty_body> serializer(request);
        co_await http::async_write_header(peer.stream(), serializer, cobalt::use_op);
        auto transfer = [&]() -> cobalt::task<void>
        {
            archive::ExtractionProgress progress{
                .stop_ = stop,
                .update_ = [session, file = std::shared_ptr<TransferFile>{},
                            ordinal = std::uint64_t{}](const fs::path& path, std::int64_t size,
                                                       std::uint64_t written) mutable
                {
                    if (!written)
                    {
                        file = std::make_shared<TransferFile>();
                        auto name = path.generic_u8string();
                        file->name_.assign(name.begin(), name.end());
                        file->size_ = size;
                        file->id_ = ++ordinal;
                        session->file_.write(file);
                    }
                    else
                        file->written_ = written;
                }};
            archive::ArchiveStream source(std::move(files), *input.profile_, input.level_,
                                          config.uploadWorkers(), executor, std::move(progress),
                                          block);
            http_detail::ChunkBuffer buffer(capacity);
            for (;;)
            {
                const auto size = co_await source.read(buffer.payload());
                const auto frame = buffer.frame(size);
                co_await asio::async_write(peer.stream(), frame,
                                           http_detail::WriteRemaining{frame.size()},
                                           cobalt::use_op);
                if (size == 0)
                {
                    break;
                }
                session->total_ += size;
            }
        };
        auto readResponse = [&]() -> cobalt::task<void>
        {
            beast::flat_buffer buffer;
            http::response_parser<http::string_body> parser;
            parser.body_limit(65536);
            co_await http::async_read(peer.stream(), buffer, parser, cobalt::use_op);
            if (parser.get().result_int() != 200)
                throw std::runtime_error("HTTP " + std::to_string(parser.get().result_int()));
        };
        // Wait for both TLS operations before destroying the stream. On Windows a second
        // cancellation after closesocket could otherwise target a recycled native handle.
        std::exception_ptr failure;
        auto guarded = [&](cobalt::task<void> op) -> cobalt::task<void>
        {
            try
            {
                co_await std::move(op);
            }
            catch (...)
            {
                if (!failure)
                    failure = std::current_exception();
                boost::system::error_code ignored;
                peer.stream().next_layer().cancel(ignored);
                peer.stream().next_layer().shutdown(tcp::socket::shutdown_both, ignored);
            }
        };
        auto upload = [&]() -> cobalt::task<void>
        {
            boost::scope::scope_exit finish([&] { observe_stop.request_stop(); });
            co_await cobalt::join(guarded(transfer()), guarded(readResponse()));
        };
        if (receipts)
            co_await cobalt::join(upload(), observe(std::move(receipts), remote, input, tls,
                                                    *session, observe_stop.get_token()));
        else
            co_await upload();
        if (failure)
            std::rethrow_exception(failure);
    }
} // namespace netdisk::service::http
