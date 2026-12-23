#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "ArchiveUrl.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/Upload.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/asio/write.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace archive = utils::compression;

    namespace
    {
        auto consume(core::http::StreamSource source, const ExtractionRequest& input,
                     const core::work::WorkPermit& permit,
                     const archive::ExtractionProgress& progress, std::stop_token stop)
            -> cobalt::task<void>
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
                    co_await core::work::run(permit, open);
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
                        if (stop.stop_requested())
                            throw std::runtime_error("Stopped");
                        archive::extractArchive(path, input.destination_, {}, {}, progress);
                        return true;
                    };
                    co_await core::work::run(permit, extract);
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
                co_await core::work::run(permit, cleanup);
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
            if (co_await receiveBatchArchive(std::move(replay), input.destination_, {}, permit, {},
                                             progress) != http::status::ok)
                throw archive::InvalidArchive("Invalid archive");
        }
    } // namespace

    auto downloadAndExtract(const ExtractionRequest& input, core::http::Config& config,
                            std::shared_ptr<TransferSession> session) -> cobalt::task<void>
    {
        auto stop = session->stop_.get_token();
        auto permit = co_await config.workers().acquire(core::work::WorkKind::extraction, stop);
        co_await downloadAndExtract(input, config, session, permit);
    }

    auto downloadAndExtract(const ExtractionRequest& input, core::http::Config& config,
                            std::shared_ptr<TransferSession> session,
                            core::work::WorkPermit& permit) -> cobalt::task<void>
    {
        auto stop = session->stop_.get_token();
        if (stop.stop_requested())
            throw std::runtime_error("Stopped");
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
            },
            .completed_ = [session] { ++session->completed_; }};
        if (!boost::istarts_with(input.source_, "https://") &&
            !boost::istarts_with(input.source_, "http://"))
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
                if (stop.stop_requested())
                    throw std::runtime_error("Stopped");
                archive::extractArchive(path, input.destination_, {}, {}, progress);
                return true;
            };
            co_await core::work::run(permit, extract);
            co_return;
        }
        auto receive = [&](core::http::StreamSource source)
        {
            auto counted = [session, source = std::move(source)](
                               std::span<char> buffer) mutable -> cobalt::task<std::size_t>
            {
                auto size = co_await source(buffer);
                if (session->flow_.limited())
                    co_await session->flow_.consume(size, session->stop_.get_token());
                session->extra_bytes_ += size;
                co_return size;
            };
            return consume(std::move(counted), input, permit, progress, stop);
        };
        co_await fetchArchive(input.source_, config.getClientTLS(), input.proxy_, stop, receive);
    }
} // namespace netdisk::service::http
