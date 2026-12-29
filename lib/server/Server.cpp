#include "netdisk-cpp/server/Server.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/client/IntegrityClient.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerMonitor.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"

#include "netdisk-cpp/controller/generic/security/UserAuthenticator.hpp"
#include "netdisk-cpp/controller/http/Controller.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/controller/websocket/Controller.hpp"
#include "netdisk-cpp/core/http/Server.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/server/Runtime.hpp"
#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePull.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePush.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveClient.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/BatchUploadReceipts.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"
#include "netdisk-cpp/service/http/TaskExecutor.hpp"
#include "netdisk-cpp/service/http/TransferSession.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/core/grpc/Server.hpp"
    #include "netdisk-cpp/service/grpc/ArchiveClient.hpp"
    #include "netdisk-cpp/service/grpc/UploadClient.hpp"
#endif
#ifdef NETDISK_ENABLE_HTTP3
    #include "netdisk-cpp/controller/http3/Controller.hpp"
    #include "netdisk-cpp/core/http3/Server.hpp"
#endif

#include <csignal>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <utility>

#include <boost/asio/detached.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

#include <spdlog/spdlog.h>

namespace netdisk::server
{
    namespace
    {
        auto expireUploads(core::work::WorkManager& workers,
                           service::transfer::UploadService* uploads,
                           service::transfer::TransferTaskService& tasks,
                           std::shared_ptr<spdlog::logger> logger) -> boost::cobalt::task<void>
        {
            namespace asio = boost::asio;
            const auto ex = co_await boost::cobalt::this_coro::executor;
            auto timer = std::make_shared<asio::steady_timer>(ex);
            auto stop = workers.drainToken();
            std::stop_callback cancel(stop, [ex, timer]
                                      { asio::post(ex, [timer] { timer->cancel(); }); });
            while (!stop.stop_requested())
            {
                timer->expires_after(std::chrono::minutes(5));
                try
                {
                    co_await timer->async_wait(boost::cobalt::use_op);
                    if (stop.stop_requested())
                        break;
                    auto clean = [&]
                    {
                        if (uploads)
                            uploads->cleanup();
                        tasks.receipts_.cleanup();
                        tasks.cleanup();
                    };
                    co_await core::work::run(workers, core::work::WorkKind::file, clean, stop);
                }
                catch (...)
                {
                    if (!stop.stop_requested())
                        SPDLOG_LOGGER_WARN(logger, "Upload cleanup deferred");
                }
            }
        }
        auto readPem(const std::filesystem::path& path) -> std::string
        {
            std::ifstream input(path, std::ios::binary);
            if (!input)
            {
                throw std::runtime_error("Cannot open TLS PEM file");
            }
            std::string pem{std::istreambuf_iterator<char>(input),
                            std::istreambuf_iterator<char>()};
            if (pem.empty() || input.bad())
            {
                throw std::runtime_error("Cannot read TLS PEM file");
            }
            return pem;
        }
    } // namespace

    void ServerOptions::validate() const
    {
        work_.validate();
        utils::ssl::validateHelloLimit(hello_bytes_);
        if (!tls_verify_peer_ && !trust_.pem().empty())
            throw std::invalid_argument("--tls-ca-file requires TLS peer verification");
        if (http_port_ == 0 || grpc_port_ == 0 || http3_port_ == 0)
        {
            throw std::invalid_argument("Invalid listening port");
        }
        if (http3_max_packet_ < 1200UZ || http3_max_packet_ > 16384UZ)
            throw std::invalid_argument("Invalid --http3-max-packet (expected 1200-16384)");
        if (http3_uso_ != "auto" && http3_uso_ != "on" && http3_uso_ != "off")
            throw std::invalid_argument("Invalid --http3-uso (expected auto, on, or off)");
        if (threads_ == 0)
        {
            throw std::invalid_argument("--threads must be positive");
        }
        if (shutdown_timeout_.count() <= 0 || !std::in_range<unsigned>(shutdown_timeout_.count()))
        {
            throw std::invalid_argument("Invalid --shutdown-timeout");
        }
        if (tls_cert_chain_.empty() != tls_private_key_.empty())
        {
            throw std::invalid_argument("--tls-cert-chain and --tls-private-key must be paired");
        }
        if (resumable_upload_ != "off" && resumable_upload_ != "http" &&
            resumable_upload_ != "grpc" && resumable_upload_ != "both")
            throw std::invalid_argument("Invalid --resumable-upload");
        if ((resumable_upload_ == "grpc" || resumable_upload_ == "both") && !grpc_port_)
            throw std::invalid_argument("Resumable gRPC uploads require --grpc-port");
        if (task_history_ != "memory" && task_history_ != "sqlite")
            throw std::invalid_argument("Invalid --task-history");
        if (archive_resume_ != "off" && archive_resume_ != "sqlite")
            throw std::invalid_argument("Invalid --archive-resume");
        if (archive_receipts_ != "memory" && archive_receipts_ != "sqlite")
            throw std::invalid_argument("Invalid --archive-receipts");
        if (upload_verification_ != "stream" && upload_verification_ != "readback")
            throw std::invalid_argument("Invalid --upload-verification");
        if (http3_port_)
        {
#ifndef NETDISK_ENABLE_HTTP3
            throw std::invalid_argument("--http3-port requires NETDISK_ENABLE_HTTP3=ON");
#else
            if (tls_cert_chain_.empty())
            {
                throw std::invalid_argument("HTTP/3 requires explicit TLS certificate and key");
            }
#endif
        }
        if (!grpc_port_)
        {
            return;
        }
#ifndef NETDISK_ENABLE_GRPC
        throw std::invalid_argument("--grpc-port requires NETDISK_ENABLE_GRPC=ON");
#else
        if (grpc_port_ == http_port_)
        {
            throw std::invalid_argument("HTTPS and gRPC require separate ports");
        }
        if (tls_cert_chain_.empty())
        {
            throw std::invalid_argument("gRPC requires explicit TLS certificate and key");
        }
#endif
    }

    Server::Server(ServerOptions options, Dependencies dependencies)
        : options_(std::move(options)), dependencies_(std::move(dependencies))
    {
    }

    auto Server::trySetWorkMode(core::work::WorkMode mode) -> core::work::ModeChangeResult
    {
        std::lock_guard lock(mutex_);
        if (!workers_ || stop_ || state_ != State::running)
            return core::work::ModeChangeResult::stopping;
        return workers_->trySetMode(mode);
    }

    auto Server::workStatistics() const -> core::work::WorkStatistics
    {
        std::lock_guard lock(mutex_);
        return workers_ ? workers_->statistics() : final_stats_;
    }

    void Server::requestStop() noexcept
    {
        stop_.store(true);
        stop_.notify_all();
    }

    void Server::fail(std::exception_ptr failure)
    {
        std::lock_guard lock(mutex_);
        if (!failure_)
        {
            failure_ = std::move(failure);
        }
        requestStop();
    }

    void Server::run()
    {
        auto initial = State::created;
        if (!state_.compare_exchange_strong(initial, State::starting))
        {
            throw std::logic_error("Server can only run once");
        }
        try
        {
            options_.validate();
            if (!dependencies_.logger_)
            {
                throw std::invalid_argument("Missing server logger");
            }
            if (!stop_)
            {
                serve();
            }
            if (failure_)
            {
                std::rethrow_exception(failure_);
            }
            state_ = State::stopped;
        }
        catch (...)
        {
            state_ = State::failed;
            throw;
        }
    }

    auto Server::trySetTransferLimits(service::transfer::TransferLimits limits) -> bool
    {
        std::lock_guard lock(mutex_);
        if (!workers_ || stop_ || state_ != State::running)
            return false;
        workers_->transfers_->update(limits);
        return true;
    }

    void Server::serve()
    {
        auto report = [this](std::exception_ptr error) { fail(std::move(error)); };
        Runtime runtime(report);
        auto& io = runtime.context();
        core::work::WorkManager workers(io.get_executor(), options_.work_);
        workers.transfers_ = std::make_shared<service::transfer::TransferResourceManager>(
            io.get_executor(), options_.limits_, workers.stopToken());
        const boost::scope::scope_exit detach(
            [&]
            {
                std::lock_guard lock(mutex_);
                final_stats_ = workers.statistics();
                workers_ = nullptr;
            });
        controller::security::UserAuthenticator users;
        controller::http::security::AuthorizationManager authorization;
        core::http::Config config(options_.http_port_, options_.threads_, &dependencies_.users_,
                                  &users, &authorization, workers, options_.tls_verify_peer_,
                                  options_.trust_);
        const bool persistent = options_.archive_receipts_ == "sqlite";
        auto stores = repository::openTransferStores(
            dependencies_.users_, {.resumable_ = options_.resumable_upload_ != "off",
                                   .persistent_receipts_ = persistent,
                                   .persistent_tasks_ = options_.task_history_ == "sqlite",
                                   .resume_archives_ = options_.archive_resume_ == "sqlite"});
        std::unique_ptr<service::transfer::UploadService> uploads;
        const bool both = options_.resumable_upload_ == "both";
        if (stores.uploads_)
            uploads = std::make_unique<service::transfer::UploadService>(
                std::move(stores.uploads_), options_.upload_verification_ == "readback", both);
        if (both || options_.resumable_upload_ == "http")
            config.uploads_ = uploads.get();
        service::transfer::BatchDownloadService batches(
            [&users](std::string_view name, std::string_view digest)
            {
                if (auto tokens = users.getTokens(std::string(name)))
                    for (const auto& token : *tokens)
                    {
                        utils::Sha256 hash;
                        hash.add(token);
                        if (hash.digest() == digest)
                            return true;
                    }
                return false;
            },
            workers.drainToken());
        config.batches_ = &batches;
        service::transfer::TransferTaskService::Prepare grpc_upload, pull, grpc_pull,
            verified_upload;
        if (options_.tls_verify_peer_)
        {
            verified_upload = service::transfer::uploadExecutor(
                workers, options_.trust_, service::http::sendTaskArchive, client::planUpload);
            pull = service::transfer::pullExecutor(
                workers, options_.trust_, service::http::readTaskArchive, client::planDownload);
        }
#ifdef NETDISK_ENABLE_GRPC
        if (options_.tls_verify_peer_)
            grpc_pull = service::transfer::pullExecutor(
                workers, options_.trust_, service::grpc::readTaskArchive, client::planDownload);
        grpc_upload = service::transfer::uploadExecutor(
            workers, options_.trust_, service::grpc::sendTaskArchive, client::planUpload);
#endif
        service::transfer::TransferTaskService tasks(
            io.get_executor(), workers, options_.work_, service::http::taskExecutor(config),
            std::move(grpc_upload), std::move(pull), std::move(grpc_pull),
            std::move(verified_upload));
        tasks.incremental_.resume_enabled_ = options_.archive_resume_ == "sqlite";
        service::transfer::TaskReceiptLookups lookups;
        lookups.trust_ = options_.trust_;
        if (options_.tls_verify_peer_)
            lookups.https_ = service::http::lookupArchive;
#ifdef NETDISK_ENABLE_GRPC
        lookups.grpc_ = service::grpc::lookupArchive;
#endif
        tasks.monitor_ = std::make_shared<service::runtime::ServerMonitor>(workers);
        tasks.hello_bytes_ = options_.hello_bytes_;
        tasks.allow_archive_links_ = options_.allow_archive_links_;
        tasks.integrity_.peer_ = [this](service::integrity::Context& c,
                                        const service::integrity::Request& q,
                                        service::integrity::Partner p, std::int64_t owner)
        {
            return client::verifyPeer(c, q, std::move(p), owner, options_.trust_,
                                      options_.tls_verify_peer_, options_.hello_bytes_);
        };
        tasks.inspect_peer_ = [this, &workers](service::transfer::TaskRequest input,
                                               std::stop_token stop,
                                               service::transfer::PreflightSession& progress)
        {
            if (!input.hello_bytes_)
                input.hello_bytes_ = options_.hello_bytes_;
            return client::inspectPeer(workers, options_.trust_, options_.tls_verify_peer_,
                                       options_.allow_archive_links_, std::move(input), stop,
                                       progress);
        };
        tasks.initialize(std::move(stores.tasks_), std::move(lookups));
        tasks.receipts_.initialize(std::move(stores.receipts_));
        tasks.incremental_.store_ = std::move(stores.archive_resume_);
        tasks.incremental_.allow_receive_ = persistent;
        tasks.incremental_.recover();
        tasks.receipts_.cross_ = options_.grpc_port_.has_value();
        config.tasks_ = &tasks;
        service::session::SessionService sessions(
            workers, dependencies_.users_,
            [&users](std::int64_t owner, const std::string& token,
                     const std::optional<std::string>& verified)
            { return users.revoke(owner, token, verified); });
        sessions.onRevoke([&batches](std::int64_t owner, std::string_view digest)
                          { batches.revokeSession(owner, digest); });
        config.sessions_ = &sessions;
        config.http3_port_ = options_.http3_port_.value_or(0);
        core::http::Server http(io.get_executor(), config);
        http.setLogger(dependencies_.logger_);
        const auto receipts =
            std::make_shared<service::http::BatchUploadReceipts>(io.get_executor());
        const controller::http::SharedDownloads shared_downloads{
            .files_ = std::make_shared<service::http::FileDownloads>(io.get_executor(),
                                                                     workers.drainToken()),
            .tickets_ = std::make_shared<service::http::ArchiveTickets>(io.get_executor(),
                                                                        workers.drainToken()),
        };
        controller::http::registerAll(http, receipts, shared_downloads);
        controller::websocket::registerAll(http, receipts);
        std::string chain, key;
        if (!options_.tls_cert_chain_.empty())
        {
            chain = readPem(options_.tls_cert_chain_);
            key = readPem(options_.tls_private_key_);
        }
        http.initSSL(chain, key);
        try
        {
            http.prepare({options_.listen_address_, options_.http_port_});
        }
        catch (const std::exception& error)
        {
            SPDLOG_LOGGER_ERROR(dependencies_.logger_, "HTTP listener stopped: {}", error.what());
            throw;
        }
#ifdef NETDISK_ENABLE_HTTP3
        std::unique_ptr<core::http3::Server> http3;
        if (options_.http3_port_)
        {
            core::http3::ServerOptions h3_opts{
                .max_udp_payload_ = options_.http3_max_packet_,
                .uso_mode_ = options_.http3_uso_,
                .uso_latch_ = true,
                .bbr_ = false,
            };
            http3 = std::make_unique<core::http3::Server>(io.get_executor(), config,
                                                          std::move(h3_opts));
            http3->setLogger(dependencies_.logger_);
            controller::http3::registerAll(*http3, receipts, shared_downloads);
            http3->initSSL(chain, key);
            try
            {
                http3->prepare({options_.http3_listen_address_, *options_.http3_port_});
            }
            catch (const std::exception& error)
            {
                SPDLOG_LOGGER_ERROR(dependencies_.logger_, "HTTP/3 listener stopped: {}",
                                    error.what());
                throw;
            }
        }
#endif
        boost::asio::signal_set signals(io, SIGINT, SIGTERM);
#ifdef NETDISK_ENABLE_GRPC
        std::unique_ptr<core::grpc::Server> rpc;
#endif
        runtime.start(options_.threads_);
        try
        {
            signals.async_wait(
                [this](boost::system::error_code error, int)
                {
                    if (!error)
                    {
                        requestStop();
                    }
                });
#ifdef NETDISK_ENABLE_GRPC
            if (options_.grpc_port_ && !stop_)
            {
                rpc = std::make_unique<core::grpc::Server>(
                    io.get_executor(), users, workers,
                    (both || options_.resumable_upload_ == "grpc") ? uploads.get() : nullptr,
                    &batches, &sessions, &tasks, config.searches_);
                rpc->start(options_.grpc_listen_address_, *options_.grpc_port_, chain, key);
            }
#endif
            if (!stop_)
            {
                workers.start(
                    [logger = dependencies_.logger_](const core::work::WorkStatistics& s)
                    {
                        SPDLOG_LOGGER_INFO(
                            logger,
                            "Work mode={} general={} target={} archive={} upload={} extraction={} "
                            "login={} cpu_bp={} switches={} adjustments={} reason={} "
                            "provision_failures={}",
                            core::work::modeName(s.mode_), s.general_.threads_, s.general_.target_,
                            s.archive_.threads_, s.upload_.threads_, s.extraction_.threads_,
                            s.login_.threads_, s.cpu_busy_ ? static_cast<int>(*s.cpu_busy_) : -1,
                            s.mode_changes_, s.target_changes_, s.reason_, s.provision_failures_);
                    });
                {
                    std::lock_guard lock(mutex_);
                    workers_ = &workers;
                }
                if (uploads || persistent || tasks.persistent())
                    boost::cobalt::spawn(
                        boost::asio::make_strand(io),
                        expireUploads(workers, uploads.get(), tasks, dependencies_.logger_),
                        boost::asio::detached);
                http.start(report);
#ifdef NETDISK_ENABLE_HTTP3
                if (http3)
                {
                    http3->start(report);
                }
#endif
#ifdef NETDISK_ENABLE_GRPC
                if (rpc)
                {
                    rpc->setReady(true);
                }
#endif
                state_ = State::running;
                SPDLOG_LOGGER_INFO(dependencies_.logger_,
                                   "Server ready, HTTPS port {}, HTTP/3 port {}, gRPC port {}",
                                   options_.http_port_, options_.http3_port_.value_or(0),
                                   options_.grpc_port_.value_or(0));
                stop_.wait(false);
            }
        }
        catch (...)
        {
            fail(std::current_exception());
        }
        state_ = State::draining;
        const auto deadline = std::chrono::steady_clock::now() + options_.shutdown_timeout_;
#ifdef NETDISK_ENABLE_GRPC
        if (rpc)
        {
            rpc->setReady(false);
        }
#endif
        const auto before = workers.statistics();
        const auto draining = std::chrono::steady_clock::now();
        tasks.beginDrain();
        workers.beginDrain(deadline);
        http.requestStop(deadline);
#ifdef NETDISK_ENABLE_HTTP3
        if (http3)
        {
            http3->requestStop(deadline);
        }
#endif
        service::http::stopTransfers(io);
        boost::system::error_code ignored;
        (void)signals.cancel(ignored);
#ifdef NETDISK_ENABLE_GRPC
        if (rpc)
        {
            rpc->shutdown(deadline);
        }
#endif
        state_ = State::stopping;
        runtime.join();
        workers.requestStop();
        workers.join();
        const auto now = std::chrono::steady_clock::now();
        const auto after = workers.statistics();
        SPDLOG_LOGGER_INFO(
            dependencies_.logger_,
            "Worker drain outstanding={} remaining={} transfers={} elapsed_ms={} "
            "provision_failures={}",
            before.outstanding(), after.outstanding(), after.transfers_,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - draining).count(),
            after.provision_failures_);
        if (now > deadline + std::chrono::milliseconds(50))
        {
            SPDLOG_LOGGER_WARN(
                dependencies_.logger_, "Shutdown finished {} ms past network deadline",
                std::chrono::duration_cast<std::chrono::milliseconds>(now - deadline).count());
        }
    }
} // namespace netdisk::server
