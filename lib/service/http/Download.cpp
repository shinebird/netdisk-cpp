#include "DownloadRange.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/core/http/detail/WriteStream.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/ArchiveReader.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/service/http/TransferFlow.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <format>

#include <boost/asio/random_access_file.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace http = boost::beast::http;
    namespace fs = std::filesystem;
    namespace compression = utils::compression;
    auto archiveStatus(transfer::ArchiveError error) -> http::status
    {
        using enum transfer::ArchiveError;
        switch (error)
        {
        case invalid:
            return http::status::bad_request;
        case denied:
            return http::status::forbidden;
        case missing:
            return http::status::not_found;
        case too_large:
            return http::status::payload_too_large;
        case conflict:
            return http::status::conflict;
        default:
            return http::status::internal_server_error;
        }
    }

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

        auto sendArchive(transfer::ArchivePlan plan, std::string name,
                         core::http::Connection& connection, core::http::Config& config,
                         const transfer::TransferFlow& flow, bool native = false,
                         std::string_view clear_cookie = {}) -> cobalt::task<void>
        {
            const auto* profile = plan.profile_;
            name += profile->extension_;
            auto fields = attachment(name);
            if (!clear_cookie.empty())
            {
                fields.set(http::field::set_cookie, clear_cookie);
                fields.set(http::field::cache_control, "no-store");
            }
            if (native)
            {
                if (plan.links_)
                    fields.set("Netdisk-Archive-Links", "1");
                if (!plan.plan_digest_.empty())
                    fields.set("Netdisk-Archive-Plan-SHA256", transfer::hex(plan.plan_digest_));
                if (plan.plan_digest_.empty()
                        ? plan.inputs_.front().layout_ == compression::ArchiveLayout::relative
                        : plan.relative_)
                    fields.set("Netdisk-Archive-Layout", "relative");
                fields.set("Netdisk-Archive-Method", profile->method_);
                fields.set("Netdisk-Archive-Codec", profile->codec_);
                fields.set("Netdisk-Archive-Level", std::to_string(plan.level_));
            }
            static_assert(static_cast<std::size_t>(compression::TarBlockSize::medium) ==
                          core::http::detail::download_block_size);
            static_assert(static_cast<std::size_t>(compression::TarBlockSize::large) ==
                          core::http::detail::download_large_block_size);
            const auto stop = config.workers().stopToken();
            auto permit =
                co_await config.workers().acquire(core::work::WorkKind::stream_output, stop);
            transfer::ArchiveReader archive(std::move(plan), permit,
                                            co_await cobalt::this_coro::executor, stop);
            const auto type =
                contentType(std::string("download") + std::string(profile->extension_));
            co_await connection.streamReply(
                http::status::ok,
                pacedSource([&archive](std::span<char> block) -> cobalt::task<std::size_t>
                            { return archive.read(block); }, flow, stop),
                std::nullopt, type, config, fields, profile->method_ == "tar");
        }

    } // namespace

    auto downloadArchive(const transfer::ArchiveRequest& request,
                         core::http::Connection& connection, core::http::Config& config,
                         std::string clear_cookie) -> cobalt::task<void>
    {
        auto flow = downloadFlow(connection, config);
        const auto active = config.workers().trackTransfer();
        const auto stop = config.workers().stopToken();
        auto prepare = [&]
        {
            return request.incremental_ ? request.incremental_->sending()
                                        : transfer::prepareArchive(request, stop);
        };
        auto plan =
            co_await core::work::run(config.workers(), core::work::WorkKind::file, prepare, stop);
        if (!plan)
            co_return co_await connection.errorReply(archiveStatus(plan.error()),
                                                     "Cannot prepare archive", config);
        co_await sendArchive(std::move(*plan), "files", connection, config, flow, true,
                             clear_cookie);
    }

    auto downloadFile(const DownloadOptions& options, core::http::Connection& connection,
                      core::http::Config& config, const FileClaim* claim) -> cobalt::task<void>
    {
        auto flow = downloadFlow(connection, config);
        const auto active = config.workers().trackTransfer();
        const auto stop = config.workers().stopToken();
        if (const auto* paths = std::get_if<std::vector<fs::path>>(&options.source_))
        {
            auto prepare = [&] { return transfer::legacyArchiveInputs(*paths, stop); };
            auto inputs = co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                                   prepare, stop);
            if (!inputs)
            {
                co_return co_await connection.errorReply(archiveStatus(inputs.error()),
                                                         inputs.error() ==
                                                                 transfer::ArchiveError::conflict
                                                             ? "Conflicting top-level archive names"
                                                             : "Unable to archive selected path",
                                                         config);
            }
            transfer::ArchivePlan plan{std::move(*inputs), options.profile_, options.level_};
            co_return co_await sendArchive(std::move(plan),
                                           options.alias_.empty() ? "files" : options.alias_,
                                           connection, config, flow);
        }
        std::error_code error;
        fs::path path;
        bool directory{}, regular{};
        auto inspect = [&]
        {
            if (options.batch_)
            {
                try
                {
                    transfer::checkBatchPath(std::get<fs::path>(options.source_));
                }
                catch (const std::system_error& e)
                {
                    error = e.code();
                    return;
                }
            }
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
        const auto file_policy = connection.getRequestProxy()->method() == http::verb::head ||
                                         options.batch_ || options.profile_
                                     ? core::work::WorkPolicy::requires_worker
                                     : core::work::WorkPolicy::admitted_transfer;
        co_await core::work::run(config.workers(), core::work::WorkKind::file, inspect, stop,
                                 file_policy);
        if (error)
        {
            const auto status = error == std::errc::permission_denied ? http::status::forbidden
                                                                      : http::status::not_found;
            co_return co_await connection.errorReply(status, "Unable to access download path",
                                                     config);
        }
        if (claim &&
            (directory != claim->ticket_->directory_ || path != claim->ticket_->canonical_))
            co_return co_await connection.errorReply(http::status::precondition_failed,
                                                     "File version mismatch", config);
        if ((!directory || (options.versioned_ && !claim)) && !regular)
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
            transfer::ArchivePlan plan{std::move(inputs), options.profile_, options.level_};
            co_return co_await sendArchive(std::move(plan), std::move(name), connection, config,
                                           flow);
        }
        std::optional<compression::CachedArchive> archive;
        if (directory)
        {
            if (claim && !claim->first_ && claim->ticket_->storage_.expired())
                co_return co_await connection.errorReply(http::status::precondition_failed,
                                                         "Directory cache expired", config);
            auto cache = [&] { return config.getCompressConfig()->prepareDirectory(path); };
            archive = co_await core::work::run(config.workers(),
                                               core::work::WorkKind::cached_directory, cache);
            if (claim && !claim->first_ && claim->ticket_->storage_.lock() != archive->storage_)
                co_return co_await connection.errorReply(http::status::precondition_failed,
                                                         "Directory cache changed", config);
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
        const auto size = co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                                   open, stop, file_policy);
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
        if (claim || options.batch_)
        {
            const auto tag = "\"" + initial.version_ + "\"";
            const auto condition = connection.getRequestProxy()->operator[](http::field::if_range);
            if (!condition.empty() && condition != tag)
                co_return co_await connection.errorReply(http::status::precondition_failed,
                                                         "File version mismatch", config);
            fields.set(http::field::etag, tag);
            fields.set(http::field::cache_control, "private, no-store");
            if (claim && claim->first_)
                fields.set(http::field::set_cookie, claim->cookie_);
        }
        if (options.versioned_)
            fields.set("Netdisk-File-Version", initial.version_);
        fields.set(http::field::accept_ranges, "bytes");
        auto header = connection.getRequestProxy()->operator[](http::field::range);
        // aria2 requests bytes=0- even on the first GET. An empty representation
        // can only be returned in full, never as a zero-length 206.
        if (options.batch_ && !size && header == "bytes=0-")
            header = {};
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
        if (claim && claim->first_)
        {
            if (archive)
            {
                claim->ticket_->storage_ = archive->storage_;
                claim->ticket_->version_ = initial.version_;
            }
            claim->ticket_->ready_.store(true);
        }
        auto retain = [&]
        {
            auto timer = std::make_shared<asio::steady_timer>(executor, std::chrono::seconds(5));
            // Cache retention is optional during shutdown. Do not keep the runtime alive for it.
            auto cancel = [timer]
            { asio::post(timer->get_executor(), [timer] { timer->cancel(); }); };
            auto drain = std::make_shared<std::stop_callback<decltype(cancel)>>(
                config.workers().drainToken(), cancel);
            timer->async_wait(
                [timer, drain, keep = std::move(*archive)](boost::system::error_code) {});
        };
        auto source = pacedSource(core::http::fromFile(file, range->offset_), flow, stop);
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
                                              unchanged, stop, file_policy))
                    throw std::runtime_error("File changed during download");
                co_return n;
            };
            if (!remaining &&
                !co_await core::work::run(config.workers(), core::work::WorkKind::file, unchanged,
                                          stop, file_policy))
                co_return co_await connection.errorReply(http::status::precondition_failed,
                                                         "File version mismatch", config);
            try
            {
                co_await connection.streamReply(
                    header.empty() ? http::status::ok : http::status::partial_content, read,
                    range->count_, contentType(path), config, fields);
            }
            catch (...)
            {
                // Keep the original .7z briefly available for a retry after a disconnect.
                if (archive)
                    retain();
                throw;
            }
        }
        else
            co_await connection.streamReply(
                header.empty() ? http::status::ok : http::status::partial_content,
                std::move(source), range->count_, contentType(path), config, fields);
        if (archive)
            retain();
    }
    auto downloadMapping(std::string_view script, std::string_view version,
                         core::http::Connection& connection, core::http::Config& config)
        -> boost::cobalt::task<void>
    {
        auto fields = attachment(transfer::restore_name);
        fields.set(http::field::cache_control, "private, no-store");
        fields.set(http::field::accept_ranges, "bytes");
        const auto tag = "\"" + std::string(version) + "\"";
        fields.set(http::field::etag, tag);
        auto& request = connection.getRequestProxy();
        const auto condition = request->operator[](http::field::if_range);
        if (!condition.empty() && condition != tag)
            co_return co_await connection.errorReply(http::status::precondition_failed,
                                                     "Mapping version mismatch", config);
        const auto rangeText = request->operator[](http::field::range);
        const auto range = detail::selectRange(rangeText, script.size());
        if (!range)
        {
            fields.set(http::field::content_range, "bytes */" + std::to_string(script.size()));
            co_return co_await connection.staticBodyReply(http::status::range_not_satisfiable, "",
                                                          0, "text/plain", config, fields);
        }
        if (!rangeText.empty())
            fields.set(http::field::content_range,
                       [&]() NO_INLINE
                       {
                           return std::format("bytes {}-{}/{}", range->offset_,
                                              range->offset_ + range->count_ - 1, script.size());
                       }());
        co_await connection.staticBodyReply(
            rangeText.empty() ? http::status::ok : http::status::partial_content,
            script.substr(range->offset_, range->count_), range->count_, "application/octet-stream",
            config, fields);
    }
} // namespace netdisk::service::http
