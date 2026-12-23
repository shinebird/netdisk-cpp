#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "ClientValidation.hpp"
#include "PreflightControl.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"
#include "netdisk-cpp/service/generic/transfer/ContentPreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#endif

#include <algorithm>
#include <stdexcept>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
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
        auto preview(const ClientOptions&, work::WorkManager&, const std::string&,
                     const tx::ArchiveRequest&, utils::compression::ArchiveConflictPolicy,
                     const std::string&, bool, bool, tx::PreflightSession&)
            -> cobalt::task<tx::PreflightReport>;
        struct Check
        {
                work::WorkManager& workers_;
                std::stop_token stop_;
                tx::ArchiveRequest source_;
                tx::DestinationCheck target_;
                tx::PreflightSession* progress_{};
                std::uint64_t checked_{};

                const ClientOptions* options_{};
                const std::string* token_{};
                void configure(const ClientOptions& options, const std::string& token,
                               tx::RemotePreflight& peer)
                {
                    if (!options.compare_content_)
                        return;
                    if (target_.save_ || target_.links_ != Mode::off ||
                        !comparesExisting(target_.conflict_))
                        throw std::invalid_argument(
                            "Content comparison requires a comparison policy");
                    target_.mode_ = tx::PreflightMode::content;
                    options_ = &options;
                    token_ = &token;
                    peer.content_ = true;
                }
                auto compare(tx::RemotePreflight& peer, const tx::Manifest& entries)
                    -> cobalt::task<tx::PreflightReport>
                {
                    auto observed = *options_;
                    const auto base = progress_->snapshot().destination_hashed_bytes_;
                    observed.preflight_progress_ = [&, base](const tx::PreflightProgress& p)
                    {
                        if (p.kind_ == "destination")
                            progress_->destinationProgress(base, p.destination_hashed_bytes_);
                    };
                    auto action = [&](const std::string& id) -> cobalt::task<tx::PreflightReport>
                    {
                        peer.session_id_ = id;
                        peer.batch_token_.clear();
                        peer.reply_.clear();
                        auto r = co_await peer.inspect(target_, entries);
                        tx::checkBatch(entries, r, true);
                        if (r.comparison_->policy_ != target_.conflict_)
                            throw std::runtime_error("Unexpected comparison policy");
                        if (!r.candidates_.empty())
                        {
                            peer.batch_token_ = r.batch_token_;
                            peer.reply_ = co_await tx::hashCandidates(
                                workers_, entries, r.candidates_, *progress_, stop_);
                            auto result = co_await peer.inspect(target_, entries);
                            tx::checkBatch(entries, result, false);
                            auto& x = *result.content_;
                            if (result.comparison_->policy_ != target_.conflict_ ||
                                result.comparison_->candidates_ != r.candidates_.size() ||
                                result.comparison_->bytes_ != r.comparison_->bytes_ ||
                                x.unresolved_.files_ > r.content_->unresolved_.files_ ||
                                x.created_ != r.content_->created_)
                                throw std::runtime_error("Invalid comparison reply");
                            progress_->content("comparing_content", 0, 0, 0, x.destination_read_,
                                               r.content_->unresolved_.files_ -
                                                   x.unresolved_.files_);
                            co_return result;
                        }
                        tx::checkBatch(entries, r, false);
                        co_return r;
                    };
                    co_return co_await controlledPreflight(observed, *token_, "destination", action,
                                                           nullptr);
                }
                auto inspect(tx::RemotePreflight& peer, const tx::Manifest& entries)
                    -> cobalt::task<tx::PreflightReport>
                {
                    try
                    {
                        if (peer.content_)
                            co_return co_await compare(peer, entries);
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
                    tx::PreflightScan scan(std::move(source_), progress_, peer && peer->content_);
                    tx::PreflightReport dest;
                    tx::Manifest empty;
                    if (peer)
                    {
                        dest = co_await inspect(*peer, empty);
                        if (peer->content_ && !dest.content_)
                            co_return dest;
                    }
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

                    tx::ContentProbe probe;
                    const bool content = peer && peer->content_;
                    if (content)
                    {
                        peer->receive_digests_ = [&](const tx::Digests& input) -> cobalt::task<void>
                        {
                            co_await tx::compareContent(workers_, probe, input, *progress_, stop_);
                            dest.merge(probe.report_);
                            progress_->checking(probe.entries_.size(), dest);
                            probe = {};
                        };
                    }
                    auto local = [&](const tx::Manifest& entries) -> cobalt::task<void>
                    {
                        auto run = [&]
                        {
                            return tx::inspectDestination(target_, entries, allow, stop_,
                                                          content ? &probe.entries_ : nullptr);
                        };
                        auto r = co_await work::run(workers_, work::WorkKind::file, run, stop_);
                        checked_ += entries.size();
                        if (content && !entries.empty())
                        {
                            peer->selected_ = r.candidates_;
                            progress_->content("selecting_candidates", r.candidates_.size(),
                                               r.comparison_->bytes_);
                            probe.report_ = std::move(r);
                            if (checked_ > 1000000)
                                throw std::runtime_error("Manifest entry limit exceeded");
                            co_return;
                        }
                        dest.merge(r);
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

    auto archiveControl(const ClientOptions& options, std::string secret, std::string_view action)
        -> cobalt::task<tx::IncrementalFrame>
    {
        auto token = co_await service::http::login(options, secret);
        auto peer = remote(options, token);
        tx::IncrementalFrame f;
        f.resume_id_ = options.resume_id_;
        auto r = co_await peer->exchange(action, f);
        if (r.resume_id_ != f.resume_id_ || r.resume_state_.empty())
            throw std::runtime_error("Invalid archive resume response");
        co_return r;
    }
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
        if (in.incremental_)
            co_return co_await preview(options, workers, token, check.source_, in.conflict_,
                                       in.directory_, true, in.delta_, local);
        auto peer = remote(options, token);
        check.configure(options, token, *peer);
        co_return co_await check.upload(peer.get());
    }
    auto inspectDownload(const ClientOptions& options, work::WorkManager& workers,
                         std::string secret, const DownloadRequest& in, bool extract)
        -> cobalt::task<tx::PreflightReport>
    {
        Check check{workers, options.stop_};
        check.target_.directory_ = absoluteText(in.destination_);
        check.target_.conflict_ = in.conflict();
        if (!in.archive_ && options.compare_content_)
            throw std::invalid_argument("Content comparison requires peer");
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
        if (in.incremental_)
        {
            tx::PreflightSession tracker(options.preflight_progress_);
            if (!extract)
                throw std::invalid_argument("Incremental downloads require extraction");
            co_return co_await preview(options, workers, token, src, in.conflict(),
                                       check.target_.directory_, false, in.delta_, tracker);
        }
        auto peer = remote(options, token);
        check.configure(options, token, *peer);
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
        if ((in.compare_content_ || in.incremental_) &&
            (!comparesExisting(in.conflict_) || in.links_ != Mode::off || in.java_compatible_ ||
             (pull ? !in.pull_port_
                   : (in.peer_protocol_ != tx::PeerProtocol::grpc &&
                      (!verify || !in.verified_https_port_)))))
            throw std::invalid_argument("Content comparison requires verified peer");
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
        if (!pull &&
            (in.java_compatible_ ||
             (!in.proxy_type_.empty() && !grpc && !in.verified_https_port_) || (!verify && !grpc)))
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
        options.outbound_ = in.outbound();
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
        options.compare_content_ = in.compare_content_;
        if (in.resume_)
        {
            options.resume_id_ = in.resume_id_;
            options.resume_policy_ = "compare";
            options.recovering_ = !in.previous_task_.empty();
            options.archive_store_ = in.archive_store_;
            options.resume_owner_ = in.resume_owner_;
        }

        if (in.incremental_)
            co_return co_await preview(options, workers, in.token_, check.source_, in.conflict_,
                                       in.destination_, !pull, in.delta_, progress);
        auto peer = remote(options, in.token_);
        check.configure(options, in.token_, *peer);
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

    namespace
    {
        using Frame = tx::IncrementalFrame;
        using Plan = tx::IncrementalPlan;
        auto maintain(boost::asio::executor_arg_t, cobalt::executor ex, ClientOptions options,
                      const std::string& token, const std::string& id, unsigned version,
                      boost::asio::steady_timer& timer) -> cobalt::promise<void>
        {
            try
            {
                while (!options.stop_.stop_requested())
                {
                    timer.expires_after(std::chrono::seconds(30));
                    auto [ec] = co_await timer.async_wait(boost::asio::as_tuple(cobalt::use_op));
                    if (ec || options.stop_.stop_requested())
                        co_return;
                    Frame ping;
                    ping.id_ = id;
                    ping.version_ = version;
                    auto peer = remote(options, token);
                    co_await peer->exchange("status", ping);
                }
            }
            catch (const std::exception&)
            {
            }
        }
        auto negotiate(const ClientOptions& options, work::WorkManager& workers,
                       const std::string& token, Frame& source, Frame& target, bool upload,
                       tx::PreflightReport* estimate = nullptr,
                       tx::PreflightSession* progress = nullptr)
            -> cobalt::task<std::shared_ptr<Plan>>
        {
            auto notify = [&](const char* phase)
            {
                if (progress)
                    progress->content(phase);
                if (source.version_ == 2 && options.progress_)
                    options.progress_(Progress{phase, {}, {}, 0, 0, 0, true, upload});
            };
            notify("scanning");

            bool resume = !options.resume_id_.empty();
            if (resume)
            {
                source.resume_id_ = target.resume_id_ = options.resume_id_;
                source.resume_policy_ = target.resume_policy_ = options.resume_policy_;
                if (options.recovering_)
                    source.resume_state_ = target.resume_state_ = "PAUSED";
            }
            auto plan = std::make_shared<Plan>(upload ? source : target);
            if (resume && !upload)
                plan->recovery_ = std::make_shared<tx::ResumeSession>(
                    options.archive_store_, options.resume_owner_, target, options.recovering_);
            auto peer = remote(options, token);
            auto& open = upload ? target : source;
            auto start = co_await peer->exchange(resume ? (estimate ? "resume/preflight"
                                                           : options.recovering_ ? "resume/prepare"
                                                                                 : "resume/open")
                                                        : (estimate ? "preflight/open" : "open"),
                                                 open);
            if (start.resume_id_ != open.resume_id_)
                throw std::runtime_error("PEER_UNSUPPORTED");
            if (start.version_ != open.version_ || start.id_.size() != 16 ||
                start.phase_ != open.phase_ || start.sequence_ || !start.error_.empty())
                throw std::runtime_error("PEER_UNSUPPORTED");
            auto ex = co_await cobalt::this_coro::executor;
            boost::asio::steady_timer timer(ex);
            std::stop_source watcher;
            auto control = options;
            control.stop_ = watcher.get_token();
            auto heartbeat = maintain(boost::asio::executor_arg, ex, control, token, start.id_,
                                      open.version_, timer);
            std::uint64_t seq{};
            auto send = [&](std::string_view action, Frame& frame) -> cobalt::task<Frame>
            {
                frame.id_ = start.id_;
                frame.version_ = open.version_;
                frame.sequence_ = ++seq;
                auto r = co_await peer->exchange(action, frame);
                if (r.id_ == start.id_ && r.sequence_ == seq &&
                    (utils::compression::comparisonError(r.error_) || r.error_ == "SOURCE_CHANGED"))
                    throw std::runtime_error(r.error_);
                if (r.version_ != open.version_ || r.id_ != start.id_ || r.sequence_ != seq ||
                    !r.error_.empty())
                    throw std::runtime_error("Invalid incremental response");
                co_return r;
            };
            auto step = [&](bool onSource, Frame& frame) -> cobalt::task<Frame>
            {
                frame.version_ = open.version_;
                if (upload == onSource)
                    co_return co_await plan->advance(workers, frame, options.stop_);
                co_return co_await send("step", frame);
            };
            std::exception_ptr failure;
            try
            {
                for (;;)
                {
                    Frame next;
                    next.phase_ = "next";
                    auto manifest = co_await step(true, next);
                    if (manifest.phase_ == "done" && manifest.entries_.empty())
                        break;
                    if (manifest.phase_ != "next")
                        throw std::runtime_error("Invalid incremental batch");
                    Frame probe;
                    probe.phase_ = "probe";
                    probe.entries_ = std::move(manifest.entries_);
                    probe.resume_tag_ = std::move(manifest.resume_tag_);
                    auto candidates = co_await step(false, probe);
                    notify("comparing");
                    Frame hash;
                    hash.phase_ = "hash";
                    hash.indexes_ = std::move(candidates.indexes_);
                    auto hashed = co_await step(true, hash);
                    Frame compare;
                    compare.phase_ = "compare";
                    compare.digests_ = std::move(hashed.digests_);
                    auto compared = co_await step(false, compare);
                    Frame decide;
                    decide.phase_ = "decide";
                    decide.decisions_ = std::move(compared.decisions_);
                    co_await step(true, decide);
                }
                if (open.version_ == 2)
                {
                    for (;;)
                    {
                        Frame probe;
                        probe.phase_ = "delta-probe";
                        notify("signing");
                        auto page = co_await step(false, probe);
                        page.id_.clear();
                        page.sequence_ = 0;
                        if (page.phase_ == "delta-confirm")
                        {
                            auto finished = co_await step(true, page);
                            if (finished.phase_ != "confirmed")
                                throw std::runtime_error("Delta confirmation failed");
                            break;
                        }
                        if (page.phase_ != "signature")
                            throw std::runtime_error("Invalid signature phase");
                        if (page.last_)
                            notify("matching");
                        auto instructions = co_await step(true, page);
                        if (!page.last_)
                        {
                            if (instructions.phase_ != "signature")
                                throw std::runtime_error("Invalid signature acknowledgement");
                            continue;
                        }
                        for (;;)
                        {
                            if (instructions.phase_ != "delta-plan")
                                throw std::runtime_error("Invalid delta phase");
                            auto ack = co_await step(false, instructions);
                            if (ack.phase_ != (instructions.last_ ? "delta-confirm" : "delta-plan"))
                                throw std::runtime_error("Invalid delta acknowledgement");
                            if (instructions.last_)
                                break;
                            Frame more;
                            more.phase_ = "delta-plan";
                            instructions = co_await step(true, more);
                        }
                    }
                }
                notify(estimate ? "estimating" : "sealing");
                auto seal = [&]
                {
                    plan->seal();
                    if (estimate)
                        *estimate = plan->estimate(options.stop_);
                };
                co_await work::run(workers, work::WorkKind::file, seal, options.stop_);
                Frame end;
                end.phase_ = estimate ? "estimate" : "seal";
                end.digest_ = plan->stats_.plan_digest_;
                if (estimate)
                {
                    notify("validating");
                    auto ack = co_await send("preflight/finish", end);
                    if (ack.phase_ != "estimated" || !ack.ticket_.empty() ||
                        ack.digest_ != end.digest_ || bool(ack.estimate_) != upload)
                        throw std::runtime_error("Invalid preflight confirmation");
                    if (upload)
                        *estimate = std::move(*ack.estimate_);
                    auto& e = estimate->delta_.value();
                    auto& stats = plan->stats_;
                    if (e.block_ != bool(stats.delta_) ||
                        estimate->retained_files_ != plan->held_files_ ||
                        estimate->retained_bytes_ != plan->held_bytes_ ||
                        e.logical_bytes_ != stats.selected_.bytes_ ||
                        e.reused_file_bytes_ != stats.reused_.bytes_ ||
                        e.reused_files_ != stats.reused_.files_ ||
                        estimate->files_ != stats.selected_.files_ ||
                        (stats.delta_ &&
                         (e.reused_block_bytes_ != stats.delta_->reused_bytes_ ||
                          e.literal_bytes_ != stats.delta_->literal_bytes_ ||
                          e.signature_bytes_ != stats.delta_->signature_bytes_ ||
                          e.instruction_bytes_ != stats.delta_->instruction_bytes_)))
                        throw std::runtime_error("Delta estimate mismatch");
                    e.preflight_exchange_bytes_ = peer->exchange_bytes_;
                    e.encoded_metadata_bytes_ = peer->encoded_pages_;
                }
                else
                {
                    auto ack = co_await send("seal", end);
                    if (ack.phase_ != "sealed" || ack.digest_ != end.digest_ ||
                        ack.ticket_.size() != 16)
                        throw std::runtime_error("Incremental plan mismatch");
                    plan->key_ = {start.id_, ack.ticket_, end.digest_};
                }
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            watcher.request_stop();
            timer.cancel();
            co_await heartbeat;
            if (failure)
            {
                try
                {
                    auto recovery = options;
                    std::stop_source cancel;
                    recovery.stop_ = cancel.get_token();
                    timer.expires_after(std::chrono::seconds(3));
                    timer.async_wait(
                        [cancel](boost::system::error_code ec) mutable
                        {
                            if (!ec)
                                cancel.request_stop();
                        });
                    auto cleanup = remote(recovery, token);
                    Frame request;
                    request.id_ = start.id_;
                    request.version_ = open.version_;
                    co_await cleanup->exchange("cancel", request);
                }
                catch (const std::exception&)
                {
                }
                std::rethrow_exception(failure);
            }
            co_return plan;
        }
        auto configure(const tx::ArchiveRequest& selection,
                       utils::compression::ArchiveConflictPolicy policy,
                       const std::string& directory, Frame& source, Frame& target) -> void
        {
            if (selection.links_ != Mode::off)
                throw std::invalid_argument("Cannot combine incremental and preserved links");
            source.phase_ = "pull";
            source.policy_ = comparisonName(policy);
            source.method_ = selection.method_;
            source.codec_ = selection.codec_;
            source.level_ = selection.level_;
            target = source;
            target.phase_ = "push";
            target.directory_ = directory;
            source.paths_ = selection.paths_;
            source.base_ = selection.base_path_;
        }
        auto preview(const ClientOptions& options, work::WorkManager& workers,
                     const std::string& token, const tx::ArchiveRequest& selection,
                     utils::compression::ArchiveConflictPolicy policy, const std::string& directory,
                     bool upload, bool block, tx::PreflightSession& progress)
            -> cobalt::task<tx::PreflightReport>
        {
            Frame source, target;
            configure(selection, policy, directory, source, target);
            if (block)
                source.version_ = target.version_ = 2;
            tx::PreflightReport report;
            try
            {
                co_await negotiate(options, workers, token, source, target, upload, &report,
                                   &progress);
            }
            catch (const std::runtime_error& ex)
            {
                std::string_view code = ex.what();
                if (code == "PEER_UNSUPPORTED")
                    co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
                if (!utils::compression::comparisonError(code) &&
                    code != "DESTINATION_TYPE_CONFLICT")
                    throw;
                report = {};
                report.issue(tx::IssueOrigin::transfer, std::string(code));
            }
            co_return report;
        }
    } // namespace
    auto planUpload(const ClientOptions& options, work::WorkManager& workers,
                    const std::string& token, ArchiveUploadRequest& request) -> cobalt::task<void>
    {
        tx::ArchiveRequest input{{}, request.method_, request.codec_, request.level_,
                                 {}, request.links_};
        for (auto& path : request.sources_)
            input.paths_.push_back(absoluteText(path));
        if (request.base_path_)
            input.base_path_ = absoluteText(*request.base_path_);
        Frame source, target;
        configure(input, request.conflict_, request.directory_, source, target);
        if (request.delta_)
            source.version_ = target.version_ = 2;
        request.plan_ = co_await negotiate(options, workers, token, source, target, true);
    }
    auto planDownload(const ClientOptions& options, work::WorkManager& workers,
                      const std::string& token, DownloadRequest& request) -> cobalt::task<void>
    {
        Frame source, target;
        configure(request.archive_.value().request_, request.conflict(),
                  absoluteText(request.destination_), source, target);
        if (request.delta_)
            source.version_ = target.version_ = 2;
        request.plan_ = co_await negotiate(options, workers, token, source, target, false);
    }

} // namespace netdisk::client
