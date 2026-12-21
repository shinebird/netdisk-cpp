#include "ArchiveName.hpp"
#include "DownloadRange.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <format>
#include <map>

#include <boost/asio/random_access_file.hpp>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::service::http
{
    auto archiveNameLess(const std::filesystem::path& left, const std::filesystem::path& right)
        -> bool
    {
#ifdef _WIN32
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
        return left < right;
#endif
    }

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

        auto batchInputs(const std::vector<fs::path>& paths)
            -> std::expected<std::vector<compression::ArchiveInput>, http::status>
        {
            std::vector<compression::ArchiveInput> inputs;
            std::map<fs::path, fs::path, decltype(&archiveNameLess)> names(&archiveNameLess);
            for (const auto& path : paths)
            {
                std::error_code error;
                auto source = fs::canonical(path, error);
                if (error == std::errc::no_such_file_or_directory ||
                    error == std::errc::not_a_directory)
                {
                    continue;
                }
                if (error == std::errc::permission_denied)
                {
                    return std::unexpected(http::status::forbidden);
                }
                if (error)
                {
                    throw fs::filesystem_error("Unable to access batch download path", path, error);
                }
                if (utils::filesystem::reservedUploadPath(source))
                    throw std::system_error(std::make_error_code(std::errc::permission_denied));
                const auto status = fs::status(source);
                if (!fs::is_regular_file(status) && !fs::is_directory(status))
                {
                    return std::unexpected(http::status::bad_request);
                }
                const auto normalized = path.lexically_normal();
                auto name = normalized.has_filename() ? normalized.filename()
                                                      : normalized.parent_path().filename();
                if (name.empty() || name == "." || name == "..")
                {
                    name = source.has_filename() ? source.filename() : fs::path("root");
                }
                const auto [position, inserted] = names.try_emplace(name, source);
                if (inserted)
                {
                    inputs.push_back(
                        {.source_ = std::move(source), .entry_name_ = std::move(name)});
                    continue;
                }
                const auto& previous = position->second;
                if (previous != source &&
                    (archiveNameLess(source, previous) || archiveNameLess(previous, source) ||
                     !fs::equivalent(previous, source)))
                {
                    return std::unexpected(http::status::conflict);
                }
            }
            return inputs;
        }

        auto sendArchive(std::vector<compression::ArchiveInput> inputs, std::string name,
                         const DownloadOptions& options, core::http::Connection& connection,
                         core::http::Config& config) -> cobalt::task<void>
        {
            name += options.profile_->extension_;
            auto fields = attachment(name);
            // A larger pipe read alone cannot coalesce smaller writes from the tar producer.
            static_assert(static_cast<std::size_t>(compression::TarBlockSize::medium) ==
                          core::http::detail::download_block_size);
            const auto tar_block_size = options.profile_->method_ == "tar"
                                            ? compression::TarBlockSize::medium
                                            : compression::TarBlockSize::regular;
            auto permit = co_await config.workers().acquire(core::work::WorkKind::stream_output);
            compression::ArchiveStream archive(std::move(inputs), *options.profile_, options.level_,
                                               permit, co_await cobalt::this_coro::executor,
                                               {.stop_ = config.workers().stopToken()},
                                               tar_block_size);
            const auto type =
                contentType(std::string("download") + std::string(options.profile_->extension_));
            co_await connection.streamReply(
                http::status::ok, [&archive](std::span<char> block) -> cobalt::task<std::size_t>
                { return archive.read(block); }, std::nullopt, type, config, fields);
        }

    } // namespace

    auto downloadFile(const DownloadOptions& options, core::http::Connection& connection,
                      core::http::Config& config) -> cobalt::task<void>
    {
        const auto active = config.workers().trackTransfer();
        const auto stop = config.workers().stopToken();
        if (const auto* paths = std::get_if<std::vector<fs::path>>(&options.source_))
        {
            auto prepare = [&] { return batchInputs(*paths); };
            auto inputs = co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                                   prepare, stop);
            if (!inputs)
            {
                co_return co_await connection.errorReply(inputs.error(),
                                                         inputs.error() == http::status::conflict
                                                             ? "Conflicting top-level archive names"
                                                             : "Unable to archive selected path",
                                                         config);
            }
            co_return co_await sendArchive(std::move(*inputs),
                                           options.alias_.empty() ? "files" : options.alias_,
                                           options, connection, config);
        }
        std::error_code error;
        fs::path path;
        bool directory{}, regular{};
        auto inspect = [&]
        {
            path = fs::canonical(std::get<fs::path>(options.source_), error);
            if (!error && utils::filesystem::reservedUploadPath(path))
                error = std::make_error_code(std::errc::permission_denied);
            if (!error)
            {
                auto status = fs::status(path);
                directory = fs::is_directory(status);
                regular = fs::is_regular_file(status);
            }
        };
        co_await core::work::run(config.workers(), core::work::WorkKind::file, inspect, stop);
        if (error)
        {
            const auto status = error == std::errc::permission_denied ? http::status::forbidden
                                                                      : http::status::not_found;
            co_return co_await connection.errorReply(status, "Unable to access download path",
                                                     config);
        }
        if ((!directory || options.versioned_) && !regular)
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
            std::vector<compression::ArchiveInput> inputs{
                {.source_ = path, .entry_name_ = {}},
            };
            co_return co_await sendArchive(std::move(inputs), std::move(name), options, connection,
                                           config);
        }
        std::optional<compression::CachedArchive> archive;
        if (directory)
        {
            auto cache = [&] { return config.getCompressConfig()->prepareDirectory(path); };
            archive = co_await core::work::run(config.workers(),
                                               core::work::WorkKind::cached_directory, cache);
            path = archive->path();
            name += ".7z";
        }
        const auto executor = co_await cobalt::this_coro::executor;
        asio::random_access_file file(executor);
        const auto utf8 = path.u8string();
        boost::system::error_code ec;
        transfer::FileSnapshot initial;
        auto open = [&]() -> std::uint64_t
        {
            file.open(reinterpret_cast<const char*>(utf8.c_str()), asio::file_base::read_only, ec);
            if (ec)
                return 0;
            if (!options.versioned_)
                return file.size();
            initial = transfer::snapshot(file);
            return initial.size_;
        };
        const auto size =
            co_await core::work::run(config.workers(), core::work::WorkKind::file, open, stop);
        if (ec)
        {
            co_return co_await connection.errorReply(ec == boost::system::errc::permission_denied
                                                         ? http::status::forbidden
                                                         : http::status::not_found,
                                                     "Unable to open download", config);
        }
        if (!options.if_version_.empty() && options.if_version_ != initial.version_)
            co_return co_await connection.errorReply(http::status::precondition_failed,
                                                     "File version mismatch", config);
        auto fields = attachment(name);
        if (options.versioned_)
            fields.set("Netdisk-File-Version", initial.version_);
        fields.set(http::field::accept_ranges, "bytes");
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
        auto source = core::http::fromFile(file, range->offset_);
        if (options.versioned_)
        {
            // Do not release the last bytes until the open file has been checked again.
            auto remaining = range->count_;
            auto unchanged = [&] { return transfer::snapshot(file).version_ == initial.version_; };
            auto read = [&](std::span<char> block) -> cobalt::task<std::size_t>
            {
                auto n = co_await source(block);
                if (!n || n > remaining)
                    throw std::runtime_error("Invalid download read");
                remaining -= n;
                if (!remaining &&
                    !co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                              unchanged, stop))
                    throw std::runtime_error("File changed during download");
                co_return n;
            };
            if (!remaining && !co_await core::work::run(
                                  config.workers(), core::work::WorkKind::file, unchanged, stop))
                co_return co_await connection.errorReply(http::status::precondition_failed,
                                                         "File version mismatch", config);
            co_return co_await connection.streamReply(
                header.empty() ? http::status::ok : http::status::partial_content, read,
                range->count_, contentType(path), config, fields);
        }
        co_await connection.streamReply(
            header.empty() ? http::status::ok : http::status::partial_content, std::move(source),
            range->count_, contentType(path), config, fields);
        if (archive)
        {
            auto timer = std::make_shared<asio::steady_timer>(executor, std::chrono::seconds(5));
            // Cache retention is optional during shutdown. Do not keep the runtime alive for it.
            auto cancel = [timer]
            { asio::post(timer->get_executor(), [timer] { timer->cancel(); }); };
            auto drain = std::make_shared<std::stop_callback<decltype(cancel)>>(
                config.workers().drainToken(), cancel);
            timer->async_wait(
                [timer, drain, keep = std::move(*archive)](boost::system::error_code) {});
        }
    }
} // namespace netdisk::service::http
