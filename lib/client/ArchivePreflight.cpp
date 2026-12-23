#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "ClientValidation.hpp"
#include "PreflightControl.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#endif

#include <algorithm>
#include <stdexcept>

#include <boost/url.hpp>
namespace netdisk::client
{
    namespace tx = service::transfer;
    namespace work = core::work;
    namespace cobalt = boost::cobalt;
    namespace fs = std::filesystem;
    namespace
    {
        using Mode = utils::compression::ArchiveLinks;
        auto remote(const ClientOptions& options, const std::string& token)
            -> std::unique_ptr<tx::RemotePreflight>
        {
            validateOptions(options);
#ifdef NETDISK_ENABLE_GRPC
            if (options.protocol_ == Protocol::grpc)
                return service::grpc::preflightClient(options, token);
#endif
            return service::http::preflightClient(options, token);
        }
        struct Check
        {
                work::WorkManager& workers_;
                std::stop_token stop_;
                tx::ArchiveRequest source_;
                tx::DestinationCheck target_;
                tx::PreflightSession* progress_{};
                std::uint64_t checked_{};
                auto inspect(tx::RemotePreflight& peer, const tx::Manifest& entries)
                    -> cobalt::task<tx::PreflightReport>
                {
                    try
                    {
                        auto result = co_await peer.inspect(target_, entries);
                        if (result.comparison_.has_value() != comparesExisting(target_.conflict_) ||
                            (result.comparison_ &&
                             (result.comparison_->policy_ != target_.conflict_ ||
                              result.comparison_->candidates_ + result.comparison_->replaced_ >
                                  entries.size())) ||
                            result.estimated_skipped_.has_value() !=
                                (target_.conflict_ ==
                                 utils::compression::ArchiveConflictPolicy::skip) ||
                            (result.estimated_skipped_ &&
                             result.estimated_skipped_->files_ > entries.size()))
                            throw std::runtime_error("Archive conflict policy not acknowledged");
                        co_return result;
                    }
                    catch (...)
                    {
                        // Individual target batches have no long-running source session to query.
                        if (progress_ && stop_.stop_requested())
                            progress_->unconfirmed();
                        throw;
                    }
                }
                auto upload(tx::RemotePreflight* peer) -> cobalt::task<tx::PreflightReport>
                {
                    tx::PreflightScan scan(std::move(source_), progress_);
                    tx::PreflightReport dest;
                    tx::Manifest empty;
                    if (peer)
                        dest = co_await inspect(*peer, empty);
                    else
                        dest = tx::unavailablePreflight("DESTINATION_UNCHECKED");
                    if (progress_)
                        progress_->checking(0, dest);
                    for (;;)
                    {
                        auto step = [&] { return scan.next(stop_); };
                        auto batch =
                            co_await work::run(workers_, work::WorkKind::file, step, stop_);
                        if (batch.summary_)
                        {
                            auto& report = *batch.summary_;
                            report.merge(dest);
                            report.finish(target_.links_ == Mode::copy);
                            co_return std::move(report);
                        }
                        if (peer && dest.destination_ && !dest.incomplete_ &&
                            !batch.entries_.empty())
                        {
                            auto r = co_await inspect(*peer, batch.entries_);
                            dest.merge(r);
                            if (progress_)
                                progress_->checking(batch.entries_.size(), dest);
                        }
                    }
                }
                auto download(tx::RemotePreflight* peer, bool allow, std::string name = {})
                    -> cobalt::task<tx::PreflightReport>
                {
                    tx::PreflightReport dest;

                    auto local = [&](const tx::Manifest& entries) -> cobalt::task<void>
                    {
                        auto run = [&]
                        { return tx::inspectDestination(target_, entries, allow, stop_); };
                        auto r = co_await work::run(workers_, work::WorkKind::file, run, stop_);
                        dest.merge(r);
                        checked_ += entries.size();
                        if (progress_)
                            progress_->checking(entries.size(), dest);
                        if (checked_ > 1000000)
                            throw std::runtime_error("Manifest entry limit exceeded");
                    };
                    tx::Manifest entries;
                    co_await local(entries);
                    tx::ManifestSink sink;
                    if (target_.save_)
                    {
                        auto plan = tx::selectArchive(source_);
                        if (!plan || name.empty() ||
                            !utils::filesystem::validUploadFileName(tx::localPath(name)))
                            dest.issue(tx::IssueOrigin::destination, "INVALID_ARCHIVE_NAME");
                        else
                        {
                            entries.push_back({name + plan->profile_->extension_, "REGULAR"});
                            co_await local(entries);
                            dest.issue(tx::IssueOrigin::destination, "ARCHIVE_SIZE_UNKNOWN", {},
                                       true);
                        }
                    }
                    else if (peer)
                        sink = local;
                    auto report = tx::unavailablePreflight("URL_CONTENT_UNCHECKED");
                    if (peer)
                    {
                        report = co_await peer->scan(source_, sink);
                        if (report.estimated_skipped_ || report.comparison_)
                            throw std::runtime_error("Unexpected source estimate");
                    }
                    if (sink && report.source_ &&
                        (report.scanned_ > 1000000 ||
                         checked_ !=
                             report.files_ + report.directories_ + report.hard_ + report.symbolic_))
                    {
                        report.incomplete_ = true;
                        report.issue(tx::IssueOrigin::transfer, "MANIFEST_INCOMPLETE", {}, true);
                        dest.destination_ = false;
                    }
                    report.merge(dest);
                    if (!target_.save_)
                        report.finish(target_.links_ == Mode::copy);
                    co_return report;
                }
        };
        auto absoluteText(const fs::path& path) -> std::string
        {
            return tx::pathText(fs::absolute(path));
        }
    } // namespace
    auto inspectUpload(const ClientOptions& options, work::WorkManager& workers, std::string secret,
                       const ArchiveUploadRequest& in) -> cobalt::task<tx::PreflightReport>
    {
        validateOptions(options);
        Check check{workers, options.stop_};
        tx::PreflightSession local(options.preflight_progress_);
        check.progress_ = &local;
        local.checking(0, {});
        check.source_ = {{}, in.method_, in.codec_, in.level_, {}, in.links_};
        for (auto& path : in.sources_)
            check.source_.paths_.push_back(absoluteText(path));
        if (in.base_path_)
            check.source_.base_path_ = absoluteText(*in.base_path_);
        check.target_ = {in.directory_, in.method_, in.codec_, in.level_, in.links_, in.conflict_};
        auto token = co_await service::http::login(options, secret);
        auto peer = remote(options, token);
        co_return co_await check.upload(peer.get());
    }
    auto inspectDownload(const ClientOptions& options, work::WorkManager& workers,
                         std::string secret, const DownloadRequest& in, bool extract)
        -> cobalt::task<tx::PreflightReport>
    {
        Check check{workers, options.stop_};
        check.target_.directory_ = absoluteText(in.destination_);
        check.target_.conflict_ = in.conflict();
        if (!in.archive_)
            co_return co_await check.download(nullptr, false);
        validateOptions(options);
        auto& src = check.source_ = in.archive_->request_;
        check.target_ = {check.target_.directory_,
                         src.method_,
                         src.codec_,
                         src.level_,
                         src.links_,
                         in.conflict(),
                         !extract};
        auto token = co_await service::http::login(options, secret);
        auto peer = remote(options, token);
        tx::PreflightSession local(options.preflight_progress_);
        check.progress_ = &local;
        auto observed = options;
        observed.preflight_progress_ = {};
        co_return co_await controlledPreflight(
            observed, token, "source",
            [&](const std::string& id)
            {
                peer->session_id_ = id;
                return check.download(peer.get(), true, in.archive_->name_);
            },
            &local);
    }
    auto inspectPeer(work::WorkManager& workers, const utils::ssl::TrustStore& trust, bool verify,
                     bool allow, tx::TaskRequest in, std::stop_token stop,
                     tx::PreflightSession& progress) -> cobalt::task<tx::PreflightReport>
    {
        if (!in.validArchiveTree() || !tx::localPath(in.destination_).is_absolute())
            throw std::invalid_argument("Invalid peer request");
        const bool pull = in.kind_ != tx::TaskKind::batch_upload;
        Check check{workers, stop};
        check.progress_ = &progress;
        check.target_ = {in.destination_, in.method_, in.codec_,
                         in.level_,       in.links_,  in.conflict_};
        if (pull && !in.pull_port_)
        {
            check.target_.level_.reset();
            co_return co_await check.download(nullptr, false);
        }
        check.source_ = {in.paths_, in.method_, in.codec_, in.level_, in.base_path_, in.links_};
        const bool grpc = in.peer_protocol_ == tx::PeerProtocol::grpc;
        if (!pull && (in.java_compatible_ || !in.proxy_type_.empty() || (!verify && !grpc)))
            co_return co_await check.upload(nullptr);
        if (!verify && pull)
            throw std::invalid_argument("Verified TLS required");
        const auto host = boost::urls::parse_authority(in.host_);
        const bool legacy = !pull && !grpc && !in.verified_https_port_;
        if (!host || host->has_userinfo() || host->host().empty() ||
            (!legacy && host->has_port()) || in.host_.contains('%') || in.username_.empty() ||
            in.username_.find_first_of("\r\n") != std::string::npos ||
            in.username_.contains('\0') || in.token_.empty() ||
            !std::ranges::all_of(in.token_, [](unsigned char c) { return c > 32 && c < 127; }))
            throw std::invalid_argument("Invalid peer credentials");
        auto port = pull ? *in.pull_port_ : in.verified_https_port_.value_or(in.peer_grpc_port_);
        if (!legacy && (!port || port > 65535))
            throw std::invalid_argument("Invalid peer port");
        ClientOptions options;
        options.server_ = "https://" + in.host_;
        if (!legacy)
            options.server_ += ":" + std::to_string(port);
        options.username_ = in.username_;
        options.trust_ = trust;
        options.stop_ = stop;
        if (grpc)
        {
            options.protocol_ = Protocol::grpc;
            options.grpc_port_ = static_cast<std::uint16_t>(port);
        }
        auto peer = remote(options, in.token_);
        if (pull)
            co_return co_await controlledPreflight(
                options, in.token_, "source",
                [&](const std::string& id)
                {
                    peer->session_id_ = id;
                    return check.download(peer.get(), allow);
                },
                &progress);
        co_return co_await check.upload(peer.get());
    }
} // namespace netdisk::client
