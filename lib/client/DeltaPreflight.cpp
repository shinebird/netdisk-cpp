#include "netdisk-cpp/client/DeltaPreflight.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/DownloadClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
    #include "netdisk-cpp/service/grpc/DownloadClient.hpp"
#endif

#include <set>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
namespace netdisk::client
{
    namespace
    {
        namespace tx = service::transfer;
        namespace fs = std::filesystem;
        namespace work = core::work;
        namespace cobalt = boost::cobalt;
        namespace delta = utils::delta;
        auto connectProbe(const ClientOptions& options, const std::string& token)
            -> std::unique_ptr<tx::RemotePreflight>
        {
#ifdef NETDISK_ENABLE_GRPC
            if (options.protocol_ == Protocol::grpc)
                return service::grpc::preflightClient(options, token);
#endif
            return service::http::preflightClient(options, token);
        }

        // Keep the read-only reservation alive while matching a large local file.
        auto maintain(boost::asio::executor_arg_t, cobalt::executor ex, ClientOptions options,
                      const std::string& token, const std::string& id,
                      boost::asio::steady_timer& timer) -> cobalt::promise<std::uint64_t>
        {
            std::uint64_t bytes{};
            tx::FileProbe pulse;
            pulse.action_ = "status";
            pulse.id_ = id;
            try
            {
                while (!options.stop_.stop_requested())
                {
                    timer.expires_after(std::chrono::seconds(30));
                    auto [ec] = co_await timer.async_wait(boost::asio::as_tuple(cobalt::use_op));
                    if (ec || options.stop_.stop_requested())
                        break;
                    auto peer = connectProbe(options, token);
                    auto ack = co_await peer->probe(pulse);
                    if (ack.id_ != id)
                        break;
                    tx::accumulate(bytes, peer->exchange_bytes_);
                }
            }
            catch (const std::exception&)
            {
                // finish still verifies the reservation and the original file version.
            }
            co_return bytes;
        }

        auto upload(const ClientOptions& options, work::WorkManager& workers,
                    const std::string& token, tx::RemotePreflight& peer,
                    tx::PreflightSession& progress, const Request& in, tx::DeltaEstimate& e)
            -> cobalt::task<std::string>
        {
            const auto stop = options.stop_;
            tx::FileCandidate src{fs::absolute(in.source_)};
            auto inspect = [&] { src.inspect(true); };
            co_await work::run(workers, work::WorkKind::file, inspect, stop);
            tx::FileProbe q{
                in.directory_, tx::pathText(src.path_.filename()), {}, "open", src.size_,
                in.confirmed_};
            auto base = co_await peer.probe(q);
            if (!base.issue_.empty())
                co_return base.issue_;
            if (base.id_.size() != 16)
                throw std::runtime_error("Invalid preflight");
            q.id_ = base.id_;
            std::exception_ptr failure;
            try
            {
                std::string signatures;
                if (tx::eligibleFile(base.basis_) && tx::eligibleFile(src.size_))
                {
                    progress.content("signing");
                    auto blocks = (base.basis_ - 1) / delta::blockSize(base.basis_) + 1;
                    q.action_ = "page";
                    for (q.first_ = 0; q.first_ < blocks; q.first_ += delta::page_blocks)
                    {
                        auto page = co_await peer.probe(q);
                        if (page.id_ != q.id_ || page.basis_ != base.basis_ ||
                            page.signatures_.size() !=
                                std::min<std::uint64_t>(delta::page_blocks, blocks - q.first_) *
                                    delta::signature_bytes)
                            throw std::runtime_error("Invalid signature page");
                        signatures += page.signatures_;
                    }
                    tx::accumulate(e.signature_bytes_, signatures.size());
                    tx::accumulate(e.encoded_metadata_bytes_,
                                   signatures.size() *
                                       (options.protocol_ == Protocol::grpc ? 1 : 2));
                    tx::accumulate(e.destination_read_bytes_, base.basis_);
                }
                progress.content("matching");
                auto scan = [&]
                {
                    e.reason_.clear();
                    auto plan = src.match(base.basis_, signatures, e, stop);
                    src.verify();
                    tx::estimateFile(e, true, options.protocol_ == Protocol::grpc, base, src.size_,
                                     plan, e.reason_, 0);
                };
                auto ex = co_await cobalt::this_coro::executor;
                boost::asio::steady_timer timer(ex);
                std::stop_source watcher;
                auto control = options;
                control.stop_ = watcher.get_token();
                auto heartbeat =
                    maintain(boost::asio::executor_arg, ex, control, token, q.id_, timer);
                try
                {
                    co_await work::run(workers, work::WorkKind::file, scan, stop);
                }
                catch (...)
                {
                    failure = std::current_exception();
                }
                watcher.request_stop();
                timer.cancel();
                auto bytes = co_await heartbeat;
                if (failure)
                    std::rethrow_exception(failure);
                tx::accumulate(e.preflight_exchange_bytes_, bytes);
                q.action_ = "finish";
                if ((co_await peer.probe(q)).id_ != q.id_)
                    throw std::runtime_error("Preflight changed");
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            if (failure)
            {
                try
                {
                    q.action_ = "cancel";
                    auto cleanup = options;
                    std::stop_source cancel;
                    cleanup.stop_ = cancel.get_token();
                    auto ex = co_await cobalt::this_coro::executor;
                    boost::asio::steady_timer timer(ex, std::chrono::seconds(3));
                    timer.async_wait(
                        [cancel](boost::system::error_code ec) mutable
                        {
                            if (!ec)
                                cancel.request_stop();
                        });
                    auto session = connectProbe(cleanup, token);
                    co_await session->probe(q);
                }
                catch (...)
                {
                }
                std::rethrow_exception(failure);
            }
            co_return std::string{};
        }
        auto download(const ClientOptions& options, work::WorkManager& workers,
                      const std::string& token, tx::PreflightSession& progress,
                      const DownloadRequest& in, tx::DeltaEstimate& e) -> cobalt::task<std::string>
        {
            auto stop = options.stop_;
            auto name = tx::localPath(in.source_.substr(in.source_.find_last_of("/\\") + 1));
            auto dir = fs::absolute(in.destination_);
            tx::FileCandidate dst{dir / name};
            tx::FileProbeReply base;
            tx::FileDeltaQuery query;
            query.path_ = in.source_;
            progress.content("signing");
            auto sign = [&]
            {
                base.available_ = tx::inspectSpace(dir);
                if (!options.state_dir_.empty() && fs::exists(options.state_dir_) &&
                    fs::exists(dir) && fs::equivalent(dir, options.state_dir_))
                    throw std::invalid_argument("Download into task directory");
                dst.inspect(false);
                base.basis_ = dst.size_;
                base.exists_ = dst.exists_;
                if (dst.exists_ && !in.confirmed_)
                    return;
                query.signatures_ = dst.signatures(stop);
                if (!query.signatures_.empty())
                    query.basis_size_ = dst.size_;
            };
            co_await work::run(workers, work::WorkKind::file, sign, stop);
            if (base.exists_ && !in.confirmed_)
                co_return std::string("DESTINATION_EXISTS");
            progress.content("matching");
            tx::FileDeltaReply result;
#ifdef NETDISK_ENABLE_GRPC
            if (options.protocol_ == Protocol::grpc)
                result = co_await service::grpc::inspectFilePlan(options, token, query);
            else
#endif
                result = co_await service::http::inspectFilePlan(options, token, query);
            auto calculate = [&]
            {
                dst.verify();
                auto plan = tx::downloadSlices(result, base.basis_, &result.reason_);
                if (!in.expected_.empty() && !plan.digest_.empty() && plan.digest_ != in.expected_)
                    throw std::runtime_error("SHA-256 mismatch");
                tx::accumulate(e.signature_bytes_, query.signatures_.size());
                tx::accumulate(e.encoded_metadata_bytes_, query.signatures_.size());
                tx::accumulate(e.destination_read_bytes_, query.basis_size_);
                tx::accumulate(e.source_read_bytes_, result.scanned_);
                tx::accumulate(e.preflight_exchange_bytes_, result.exchange_);
                tx::estimateFile(e, false, options.protocol_ == Protocol::grpc, base, result.size_,
                                 plan, result.reason_, result.instructions_.size());
            };
            co_await work::run(workers, work::WorkKind::file, calculate, stop);
            co_return std::string{};
        }
    } // namespace
    auto inspectFiles(const ClientOptions& options, work::WorkManager& workers, std::string secret,
                      const std::vector<Request>& uploads,
                      const std::vector<DownloadRequest>& downloads)
        -> cobalt::task<tx::PreflightReport>
    {
        validateOptions(options);
        auto token = co_await service::http::login(options, secret);
        auto peer = connectProbe(options, token);
        tx::PreflightSession progress(options.preflight_progress_);
        tx::PreflightReport report;
        tx::DeltaEstimate e;
        std::set<fs::path, decltype(&tx::archiveNameLess)> names{&tx::archiveNameLess};
        try
        {
            for (std::size_t i = 0; i < uploads.size() + downloads.size(); ++i)
            {
                progress.checking(i, report);
                auto name = uploads.empty() ? tx::localPath(downloads[i].source_.substr(
                                                  downloads[i].source_.find_last_of("/\\") + 1))
                                            : uploads[i].source_.filename();
                std::string issue;
                if (!names.insert(name).second)
                    issue = "DUPLICATE_TARGET";
                else if (!uploads.empty())
                    issue =
                        co_await upload(options, workers, token, *peer, progress, uploads[i], e);
                else
                    issue = co_await download(options, workers, token, progress, downloads[i], e);
                if (!issue.empty())
                    report.issue(tx::IssueOrigin::destination, issue, tx::pathText(name));
            }
        }
        catch (const std::runtime_error& error)
        {
            if (std::string_view(error.what()) == "PEER_UNSUPPORTED")
                co_return tx::unavailablePreflight("PEER_UNSUPPORTED");
            throw;
        }
        if (!report.errors_)
        {
            progress.content("estimating");
            tx::accumulate(e.preflight_exchange_bytes_, peer->exchange_bytes_);
            if (names.size() > 1)
                e.reason_.clear();
            report.delta_ = std::move(e);
            tx::finishEstimate(report);
        }
        co_return report;
    }
} // namespace netdisk::client
