#include "DownloadRange.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <format>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/random_access_file.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace fs = std::filesystem;
    namespace compression = utils::compression;
    namespace
    {
        auto contentType(const fs::path& path) -> std::string_view
        {
            const auto ext = path.extension().u8string();
            return *utils::mime_type::getMimeTypes(reinterpret_cast<const char*>(ext.c_str()))
                        .begin();
        }

        auto attachment(std::string_view name) -> http::fields
        {
            std::string fallback(name);
            for (auto& c : fallback)
            {
                if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) >= 127 ||
                    c == '"' || c == '\\' || c == '/')
                    c = '_';
            }
            http::fields fields;
            fields.set(http::field::content_disposition,
                       std::format("attachment; {}",
                                   utils::url::encodeContentDispositionFileName(name, fallback)));
            return fields;
        }

        auto cachedDirectory(compression::CompressConfig& config, fs::path directory)
            -> cobalt::task<compression::CachedArchive>
        {
            using Channel = asio::experimental::concurrent_channel<void(
                boost::system::error_code, std::exception_ptr, compression::CachedArchive)>;
            const auto executor = co_await cobalt::this_coro::executor;
            auto result = std::make_shared<Channel>(executor, 1);
            asio::post(config.workers(),
                       [&config, directory = std::move(directory), result] -> void
                       {
                           try
                           {
                               result->try_send(boost::system::error_code{}, std::exception_ptr{},
                                                config.prepareDirectory(directory));
                           }
                           catch (...)
                           {
                               result->try_send(boost::system::error_code{},
                                                std::current_exception(),
                                                compression::CachedArchive{});
                           }
                       });
            auto [ec, error, archive] =
                co_await result->async_receive(asio::as_tuple(cobalt::use_op));
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            if (error)
            {
                std::rethrow_exception(error);
            }
            co_return std::move(archive);
        }
    } // namespace

    auto downloadFile(const DownloadOptions& options, core::http::Connection& connection,
                      core::http::Config& config) -> cobalt::task<void>
    {
        std::error_code error;
        auto path = fs::canonical(options.path_, error);
        if (error)
        {
            const auto status = error == std::errc::permission_denied ? http::status::forbidden
                                                                      : http::status::not_found;
            co_return co_await connection.errorReply(status, "Unable to access download path",
                                                     config);
        }
        const bool directory = fs::is_directory(path);
        if (!directory && !fs::is_regular_file(path))
        {
            co_return co_await connection.errorReply(http::status::bad_request,
                                                     "Unsupported file type", config);
        }
        const auto basename = path.filename().u8string();
        std::string name = options.alias_.empty() ? reinterpret_cast<const char*>(basename.c_str())
                                                  : options.alias_;
        if (name.empty())
        {
            name = "download";
        }
        if (options.profile_ != nullptr)
        {
            auto fields = attachment(name + std::string(options.profile_->extension_));
            compression::ArchiveStream archive(path, *options.profile_, options.level_,
                                               config.getCompressConfig()->workers(),
                                               co_await cobalt::this_coro::executor);
            const auto type =
                contentType(std::string("download") + std::string(options.profile_->extension_));
            co_return co_await connection.streamReply(
                http::status::ok,
                [&archive](std::span<char> block) -> boost::cobalt::task<std::size_t>
                { return archive.read(block); }, std::nullopt, type, config, fields);
        }
        std::optional<compression::CachedArchive> archive;
        if (directory)
        {
            archive = co_await cachedDirectory(*config.getCompressConfig(), path);
            path = archive->path();
            name += ".7z";
        }
        const auto executor = co_await cobalt::this_coro::executor;
        asio::random_access_file file(executor);
        const auto utf8 = path.u8string();
        boost::system::error_code ec;
        file.open(reinterpret_cast<const char*>(utf8.c_str()), asio::file_base::read_only, ec);
        if (ec)
        {
            co_return co_await connection.errorReply(ec == boost::system::errc::permission_denied
                                                         ? http::status::forbidden
                                                         : http::status::not_found,
                                                     "Unable to open download", config);
        }
        auto fields = attachment(name);
        fields.set(http::field::accept_ranges, "bytes");
        const std::uint64_t size = file.size();
        auto header = connection.getRequestProxy()->operator[](http::field::range);
        const auto range = detail::selectRange(header, size);
        if (!range)
        {
            fields.set(http::field::content_range,
                       [&]() NO_INLINE { return std::format("bytes */{}", size); }());
            co_return co_await connection.staticBodyReply(http::status::range_not_satisfiable, "",
                                                          0, "text/plain", config, fields);
        }
        if (!header.empty())
        {
            fields.set(http::field::content_range,
                       [&]() NO_INLINE
                       {
                           return std::format("bytes {}-{}/{}", range->offset_,
                                              range->offset_ + range->count_ - 1, size);
                       }());
        }
        co_await connection.streamReply(header.empty() ? http::status::ok
                                                       : http::status::partial_content,
                                        core::http::fromFile(file, range->offset_), range->count_,
                                        contentType(path), config, fields);
        if (archive)
        {
            auto timer = std::make_shared<asio::steady_timer>(executor, std::chrono::seconds(5));
            timer->async_wait(
                [timer, keep = std::move(*archive)](boost::system::error_code) -> void {});
        }
    }
} // namespace netdisk::service::http
