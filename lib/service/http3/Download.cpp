#include "netdisk-cpp/service/http3/Download.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/ArchiveReader.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadRange.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/compression/CompressConfig.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <chrono>
#include <filesystem>
#include <format>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/random_access_file.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::http3
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace fs = std::filesystem;
        namespace compression = utils::compression;

        auto archiveStatusCode(transfer::ArchiveError error) -> unsigned
        {
            using enum transfer::ArchiveError;
            switch (error)
            {
            case invalid:
                return 400U;
            case denied:
                return 403U;
            case missing:
                return 404U;
            case too_large:
                return 413U;
            case conflict:
                return 409U;
            default:
                return 500U;
            }
        }

        auto contentType(const fs::path& path) -> std::string_view
        {
            const auto ext = path.extension().u8string();
            return *utils::mime_type::getMimeTypes(reinterpret_cast<const char*>(ext.c_str()))
                        .begin();
        }

        auto attachmentHeaders(std::string_view name, std::uint16_t http3_port)
            -> core::http3::Headers
        {
            std::string fallback(name);
            for (char& c : fallback)
            {
                if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) >= 127 ||
                    c == '"' || c == '\\' || c == '/')
                    c = '_';
            }
            core::http3::Headers headers;
            headers.emplace_back(
                "content-disposition",
                std::format("attachment; {}",
                            utils::url::encodeContentDispositionFileName(name, fallback)));
            if (http3_port != 0)
                headers.emplace_back("alt-svc",
                                     "h3=\":" + std::to_string(http3_port) + "\"; ma=86400");
            return headers;
        }

        auto admitDownloadFlow(core::work::WorkManager& workers, std::int64_t owner)
            -> transfer::TransferFlow
        {
            auto flow = transfer::admit(workers.transfers_, owner, transfer::Direction::send);
            if (!flow)
                throw core::http::TransferBusy{};
            return std::move(*flow);
        }

        auto pace(core::http::StreamSource source, transfer::TransferFlow flow,
                  std::stop_token stop) -> core::http::StreamSource
        {
            return [source = std::move(source), flow = std::move(flow),
                    stop](std::span<char> out) mutable -> cobalt::task<std::size_t>
            {
                if (!flow.limited())
                    co_return co_await source(out);
                auto grant = co_await flow.acquire(out.size(), stop);
                auto n = co_await source(out.first(grant.size()));
                grant.commit(n);
                co_return n;
            };
        }

        auto sendArchive(transfer::ArchivePlan plan, std::string name,
                         core::http3::ResponseStream& response, core::http::Config& config,
                         const transfer::TransferFlow& flow) -> cobalt::task<void>
        {
            const auto* profile = plan.profile_;
            name += profile->extension_;
            auto headers = attachmentHeaders(name, config.http3_port_);
            if (plan.links_)
                headers.emplace_back("netdisk-archive-links", "1");
            if (!plan.plan_digest_.empty())
                headers.emplace_back("netdisk-archive-plan-sha256",
                                     transfer::hex(plan.plan_digest_));
            if (plan.plan_digest_.empty()
                    ? plan.inputs_.front().layout_ == compression::ArchiveLayout::relative
                    : plan.relative_)
                headers.emplace_back("netdisk-archive-layout", "relative");
            headers.emplace_back("netdisk-archive-method", profile->method_);
            headers.emplace_back("netdisk-archive-codec", profile->codec_);
            headers.emplace_back("netdisk-archive-level", std::to_string(plan.level_));
            const auto stop = config.workers().stopToken();
            auto permit =
                co_await config.workers().acquire(core::work::WorkKind::stream_output, stop);
            transfer::ArchiveReader archive(std::move(plan), permit,
                                            co_await cobalt::this_coro::executor, stop);
            const auto type =
                contentType(std::string("download") + std::string(profile->extension_));
            co_await response.sendStream(
                200U, type,
                pace([&archive](std::span<char> block) -> cobalt::task<std::size_t>
                     { return archive.read(block); }, flow, stop),
                std::nullopt, headers, stop);
        }
    } // namespace

    auto downloadArchive(const transfer::ArchiveRequest& request,
                         core::http3::ResponseStream& response, core::http::Config& config)
        -> cobalt::task<void>
    {
        auto flow = admitDownloadFlow(config.workers(), response.user_id_);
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
        {
            response.errorReply(archiveStatusCode(plan.error()), "Cannot prepare archive");
            co_return;
        }
        co_await sendArchive(std::move(*plan), "files", response, config, flow);
    }

    auto downloadFile(const service::http::DownloadOptions& options,
                      const core::http3::Request& request, core::http3::ResponseStream& response,
                      core::http::Config& config) -> cobalt::task<void>
    {
        auto flow = admitDownloadFlow(config.workers(), response.user_id_);
        const auto active = config.workers().trackTransfer();
        const auto stop = config.workers().stopToken();
        std::error_code error;
        fs::path path;
        bool directory = false;
        bool regular = false;
        auto inspect = [&]
        {
            path = fs::canonical(std::get<fs::path>(options.source_), error);
            if (!error && utils::filesystem::reservedUploadPath(path))
                error = std::make_error_code(std::errc::permission_denied);
            if (!error)
            {
                const auto status = fs::status(path);
                directory = fs::is_directory(status);
                regular = fs::is_regular_file(status);
            }
        };
        const auto file_policy = options.profile_ ? core::work::WorkPolicy::requires_worker
                                                  : core::work::WorkPolicy::admitted_transfer;
        co_await core::work::run(config.workers(), core::work::WorkKind::file, inspect, stop,
                                 file_policy);
        if (error)
        {
            response.errorReply(error == std::errc::permission_denied ? 403U : 404U,
                                "Unable to access download path");
            co_return;
        }
        if ((!directory || options.versioned_) && !regular)
        {
            response.errorReply(400U, "Unsupported file type");
            co_return;
        }
        const auto basename = path.filename().u8string();
        std::string name = options.alias_.empty() ? reinterpret_cast<const char*>(basename.c_str())
                                                  : options.alias_;
        if (name.empty())
            name = "download";
        if (options.profile_ != nullptr)
        {
            std::vector<compression::ArchiveInput> inputs{
                {.source_ = path, .entry_name_ = {}},
            };
            transfer::ArchivePlan plan{std::move(inputs), options.profile_, options.level_};
            co_await sendArchive(std::move(plan), std::move(name), response, config, flow);
            co_return;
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
        const auto size = co_await core::work::run(config.workers(), core::work::WorkKind::file,
                                                   open, stop, file_policy);
        if (ec)
        {
            response.errorReply(ec == boost::system::errc::permission_denied ? 403U : 404U,
                                "Unable to open download");
            co_return;
        }
        if (!options.if_version_.empty() && options.if_version_ != initial.version_)
        {
            response.errorReply(412U, "File version mismatch");
            co_return;
        }
        auto headers = attachmentHeaders(name, config.http3_port_);
        if (options.versioned_)
            headers.emplace_back("netdisk-file-version", initial.version_);
        headers.emplace_back("accept-ranges", "bytes");
        const auto range_header = request.header("range");
        const auto range = transfer::selectRange(range_header, size);
        if (!range)
        {
            headers.emplace_back("content-range",
                                 [&]() NO_INLINE { return std::format("bytes */{}", size); }());
            response.sendStaticBody(416U, "text/plain", {}, headers);
            co_return;
        }
        if (!range_header.empty())
        {
            headers.emplace_back("content-range",
                                 [&]() NO_INLINE
                                 {
                                     return std::format("bytes {}-{}/{}", range->offset_,
                                                        range->offset_ + range->count_ - 1, size);
                                 }());
        }
        auto retain = [&]
        {
            auto timer = std::make_shared<asio::steady_timer>(executor, std::chrono::seconds(5));
            auto cancel = [timer]
            { asio::post(timer->get_executor(), [timer] { timer->cancel(); }); };
            auto drain = std::make_shared<std::stop_callback<decltype(cancel)>>(
                config.workers().drainToken(), cancel);
            timer->async_wait(
                [timer, drain, keep = std::move(*archive)](boost::system::error_code) {});
        };
        auto source = pace(core::http::fromFile(file, range->offset_), flow, stop);
        if (options.versioned_)
        {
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
            {
                response.errorReply(412U, "File version mismatch");
                co_return;
            }
            try
            {
                co_await response.sendStream(range_header.empty() ? 200U : 206U, contentType(path),
                                             read, range->count_, headers, stop);
            }
            catch (...)
            {
                if (archive)
                    retain();
                throw;
            }
        }
        else
        {
            co_await response.sendStream(range_header.empty() ? 200U : 206U, contentType(path),
                                         std::move(source), range->count_, headers, stop);
        }
        if (archive)
            retain();
    }
} // namespace netdisk::service::http3
