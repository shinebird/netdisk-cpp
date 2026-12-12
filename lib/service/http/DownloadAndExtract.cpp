#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "TransferConnection.hpp"
#include "netdisk-cpp/core/http/Worker.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/asio/write.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace archive = utils::compression;

    namespace
    {
        auto consume(core::http::StreamSource source, const ExtractionRequest& input,
                     core::http::Config& config, const archive::ExtractionProgress& progress,
                     std::stop_token stop) -> cobalt::task<void>
        {
            std::array<char, 6> prefix{};
            std::size_t used = 0;
            while (used < prefix.size())
            {
                auto count = co_await source(std::span(prefix).subspan(used));
                if (!count)
                    break;
                used += count;
            }
            if (std::string_view(prefix.data(), used) == std::string_view("7z\xbc\xaf\x27\x1c", 6))
            {
                auto executor = co_await cobalt::this_coro::executor;
                asio::stream_file file(executor);
                std::shared_ptr<archive::TemporaryDirectory> temp;
                std::filesystem::path path;
                auto open = [&]
                {
                    temp = std::make_shared<archive::TemporaryDirectory>(
                        archive::archiveTemporaryRoot());
                    path = temp->location() / "input.7z";
                    const auto name = path.u8string();
                    file.open(reinterpret_cast<const char*>(name.c_str()),
                              asio::file_base::create | asio::file_base::exclusive |
                                  asio::file_base::write_only);
                    return true;
                };
                std::exception_ptr failure;
                try
                {
                    co_await core::http::runOnWorker(config.getFileExecutor(), open);
                    co_await asio::async_write(file, asio::buffer(prefix), cobalt::use_op);
                    std::array<char, 65536> block;
                    while (auto count = co_await source(block))
                    {
                        if (stop.stop_requested())
                            throw std::runtime_error("Stopped");
                        co_await asio::async_write(file, asio::buffer(block.data(), count),
                                                   cobalt::use_op);
                    }
                    auto extract = [&]
                    {
                        file.close();
                        if (!stop.stop_requested())
                            archive::extractArchive(path, input.destination_, {}, {}, progress);
                        return true;
                    };
                    co_await core::http::runOnWorker(config.extractionWorkers().get_executor(),
                                                     extract);
                }
                catch (...)
                {
                    failure = std::current_exception();
                }
                auto cleanup = [&]
                {
                    boost::system::error_code ignored;
                    if (file.is_open())
                        file.close(ignored);
                    temp.reset();
                    return true;
                };
                co_await core::http::runOnWorker(config.getFileExecutor(), cleanup);
                if (failure)
                    std::rethrow_exception(failure);
                co_return;
            }
            auto replay = [&, offset = std::size_t{}](
                              std::span<char> out) mutable -> cobalt::task<std::size_t>
            {
                if (stop.stop_requested())
                    throw std::runtime_error("Stopped");
                if (offset < used)
                {
                    auto n = std::min(used - offset, out.size());
                    std::copy_n(prefix.data() + offset, n, out.data());
                    offset += n;
                    co_return n;
                }
                co_return co_await source(out);
            };
            if (co_await receiveBatchArchive(std::move(replay), input.destination_, {},
                                             config.extractionWorkers(), {},
                                             progress) != http::status::ok)
                throw archive::InvalidArchive("Invalid archive");
        }

        template <class Stream>
        auto fetch(Stream& stream, const http::request<http::empty_body>& request,
                   const ExtractionRequest& input, core::http::Config& config,
                   const archive::ExtractionProgress& progress, std::stop_token stop)
            -> cobalt::task<std::optional<std::string>>
        {
            co_await http::async_write(stream, request, cobalt::use_op);
            boost::beast::flat_buffer buffer;
            http::response_parser<http::buffer_body> parser;
            parser.body_limit(boost::none);
            co_await http::async_read_header(stream, buffer, parser, cobalt::use_op);
            auto code = parser.get().result_int();
            if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
            {
                auto location = parser.get()[http::field::location];
                if (location.empty())
                    throw std::runtime_error("Missing redirect");
                co_return std::string(location);
            }
            if (code < 200 || code >= 300)
                throw std::runtime_error("Upstream HTTP error");
            buffer.reserve(64U * 1024U);
            co_await consume(core::http::fromHttpBody(stream, buffer, parser), input, config,
                             progress, stop);
            co_return std::nullopt;
        }
    } // namespace

    auto downloadAndExtract(const ExtractionRequest& input, core::http::Config& config,
                            std::shared_ptr<TransferSession> session) -> cobalt::task<void>
    {
        auto stop = session->stop_.get_token();
        auto strand = co_await cobalt::this_coro::executor;
        auto signal = std::make_shared<asio::cancellation_signal>();
        {
            std::stop_callback cancel(
                stop, [=]
                { asio::post(strand, [signal] { signal->emit(asio::cancellation_type::all); }); });
            if (stop.stop_requested())
                co_return;
            co_await config.extractionSlots().async_receive(
                asio::bind_cancellation_slot(signal->slot(), cobalt::use_op));
        }
        const boost::scope::scope_exit release(
            [&] { config.extractionSlots().try_send(boost::system::error_code{}, true); });
        if (stop.stop_requested())
            co_return;
        archive::ExtractionProgress progress{
            .stop_ = stop,
            .update_ = [session, file = std::shared_ptr<TransferFile>{},
                        ordinal = std::uint64_t{}](const std::filesystem::path& path,
                                                   std::int64_t size, std::uint64_t written) mutable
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
                    session->total_.fetch_add(written - file->written_.exchange(written));
            }};
        if (!input.source_.starts_with("https://") && !input.source_.starts_with("http://"))
        {
            auto text = std::string_view(input.source_);
            auto first = text.find_first_not_of(" \t\r\n\"'");
            if (first == text.npos)
                throw std::invalid_argument("Empty path");
            text = text.substr(first, text.find_last_not_of(" \t\r\n\"'") - first + 1);
            std::filesystem::path path(std::u8string(text.begin(), text.end()));
            if (!path.is_absolute())
                throw std::invalid_argument("Expected absolute path");
            auto extract = [&]
            {
                if (!stop.stop_requested())
                    archive::extractArchive(path, input.destination_, {}, {}, progress);
                return true;
            };
            co_await core::http::runOnWorker(config.extractionWorkers().get_executor(), extract);
            co_return;
        }
        auto executor = co_await cobalt::this_coro::executor;
        boost::urls::url url(input.source_);
        for (int redirects = 0; redirects <= 10; ++redirects)
        {
            bool tls = url.scheme() == "https";
            if ((!tls && url.scheme() != "http") || url.has_userinfo() || url.host().empty())
                throw std::invalid_argument("Invalid URL");
            url.remove_fragment();
            TransferConnection peer(executor, config.getClientTLS(),
                                    boost::urls::parse_authority(url.encoded_authority()).value(),
                                    stop);
            if (stop.stop_requested())
                throw std::runtime_error("Stopped");
            co_await peer.connect(tls, input.proxy_);
            std::string target = url.encoded_path().empty() ? "/" : std::string(url.encoded_path());
            if (url.has_query())
                target += "?" + std::string(url.encoded_query());
            if (!tls && input.proxy_.type_ == ProxyType::http)
                target = url.buffer();
            http::request<http::empty_body> request(http::verb::get, target, 11);
            request.set(http::field::host, url.encoded_authority());
            std::optional<std::string> location;
            if (tls)
            {
                location = co_await fetch(peer.stream(), request, input, config, progress, stop);
            }
            else
                location = co_await fetch(peer.stream().next_layer(), request, input, config,
                                          progress, stop);
            if (!location)
                co_return;
            url.resolve(boost::urls::parse_uri_reference(*location).value()).value();
        }
        throw std::runtime_error("Too many redirects");
    }
} // namespace netdisk::service::http
