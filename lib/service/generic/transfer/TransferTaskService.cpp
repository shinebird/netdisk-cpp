#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"

#include <algorithm>
#include <exception>

#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

namespace netdisk::service::transfer
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace work = core::work;
    namespace
    {
        auto timestamp() -> std::int64_t
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }
        auto peerDigest(std::string_view host, std::string_view name, PeerProtocol protocol,
                        std::uint16_t port) -> std::string
        {
            utils::Sha256 hash;
            hash.add(protocol == PeerProtocol::grpc ? "grpc" : "https");
            hash.add(std::to_string(port));
            hash.add(std::string_view("\0", 1));
            hash.add(host);
            hash.add(std::string_view("\0", 1));
            hash.add(name);
            return hash.digest();
        }
    } // namespace

    TransferTaskService::TransferTaskService(asio::any_io_executor executor,
                                             work::WorkManager& workers,
                                             const work::WorkOptions& options, Prepare prepare,
                                             Prepare grpc_upload, Prepare pull, Prepare grpc_pull,
                                             Prepare verified_https_upload)
        : executor_(std::move(executor)), registry_(asio::make_strand(executor_)),
          workers_(workers), upload_limit_(options.upload_threads_ + 4),
          extraction_limit_(options.extraction_threads_ + 4), prepare_(std::move(prepare)),
          grpc_upload_(std::move(grpc_upload)), pull_(std::move(pull)),
          grpc_pull_(std::move(grpc_pull)),
          verified_https_upload_(std::move(verified_https_upload)),
          observer_(registry_, [this](std::int64_t owner) { return readList(owner); })
    {
    }

    void TransferTaskService::initialize(repository::TransferTaskStore store,
                                         TaskReceiptLookups lookups)
    {
        store->recover(timestamp());
        store_ = std::move(store);
        lookups_ = std::move(lookups);
    }

    void TransferTaskService::cleanup()
    {
        integrity_.cleanup();
        incremental_.cleanup();
        store_->purge(timestamp());
        observer_.changed();
    }

    auto TransferTaskService::save(Row& row) -> cobalt::task<void>
    {
        auto write = [&] { store_->save(row); };
        if (store_->capabilities().inline_access_)
        {
            write();
            co_return;
        }
        // A producer owns its upload permit until destruction. Never nest a second call on it.
        // Retry admission only, never a transaction with an unknown outcome.
        for (;;)
        {
            try
            {
                co_await work::run(workers_, work::WorkKind::file, write);
                co_return;
            }
            catch (const work::WorkException& e)
            {
                if (e.code() != work::WorkError::busy)
                    throw;
            }
            asio::steady_timer wait(co_await cobalt::this_coro::executor,
                                    std::chrono::milliseconds(20));
            co_await wait.async_wait(cobalt::use_op);
        }
    }

    auto TransferTaskService::checkpoint(Row& row, const TaskSession& session,
                                         const ArchiveReceipt& expected) -> cobalt::task<void>
    {
        auto next = row;
        auto& info = next.info_;
        info.transferred_ = expected.archive_size_;
        info.processed_ = expected.extracted_size_;
        info.files_ = expected.files_;
        info.count_ = expected.files_;
        next.phase_ = repository::TaskPhase::commit_ready;
        if (session.check_)
        {
            const auto& peer = session.check_->peer_;
            const auto endpoint = boost::urls::parse_uri(peer.server_).value();
            const auto protocol = *info.peer_protocol_;
            const auto port =
                protocol == PeerProtocol::grpc ? peer.grpc_port_ : endpoint.port_number();
            info.receipt_id_ = session.check_->id_;
            next.check_ = repository::TaskCheck{
                port, peerDigest(endpoint.encoded_host(), peer.username_, protocol, port),
                expected};
        }
        co_await save(next);
        row = std::move(next);
    }

    void TransferTaskService::sample(Record& record)
    {
        if (!record.session_)
            return;
        auto& in = *record.session_;
        record.info_.rate_limited_ = in.policy_->waiting();
        record.info_.throttle_wait_ms_ = in.policy_->wait_ms_;
        record.info_.effective_limit_ = in.policy_->ceiling_;
        auto& out = record.info_;
        out.retained_files_ = in.held_files_;
        out.retained_bytes_ = in.held_bytes_;
        if (auto phase = in.delta_phase_.load())
            out.delta_phase_ = phase;
        std::shared_ptr<TransferFile> file;
        in.file_.read(file);
        if (file)
        {
            if (file->name_.size() <= 2048)
                out.file_ = file->name_;
            else
                out.file_.clear();
            out.written_ = file->written_.load();
            if (file->size_ >= 0)
                out.size_ = file->size_;
            else
                out.size_.reset();
        }
        const bool upload = out.kind_ == TaskKind::batch_upload;
        out.files_ = in.completed_.load();
        if (!upload && skipsExisting(out.conflict_))
            out.skipping_ = utils::compression::ArchiveSkipStats{in.skipped_files_.load(),
                                                                 in.skipped_bytes_.load()};
        if (!upload && comparesExisting(out.conflict_))
            out.compared_ = in.compared_.load();
        out.transferred_ = upload ? in.total_.load() : in.extra_bytes_.load();
        out.processed_ = upload ? in.extra_bytes_.load() : in.total_.load();
        if (auto total = in.count_.load(); total >= 0)
            out.count_ = total;
        if (auto received = in.received_.load(); received > 0)
            out.received_ = received;
    }

    auto TransferTaskService::prepareResume(std::int64_t owner, TaskRequest& r)
        -> cobalt::task<void>
    {
        if (!r.resume_)
            co_return;
        if (!persistent() || !incremental_.resume_enabled_ || !incremental_.store_ ||
            !r.incremental_ || r.java_compatible_ || !r.resume_id_.empty())
            throw std::invalid_argument("ARCHIVE_RESUME_DISABLED");
        utils::Sha256 sha;
        auto add = [&](std::string_view s)
        {
            sha.add(std::to_string(s.size()));
            sha.add(":");
            sha.add(s);
        };
        add(r.pull_port_ ? "pull" : "push");
        add(r.host_);
        add(r.username_);
        add(r.destination_);
        add(r.base_path_.value_or(""));
        add(r.method_);
        add(r.codec_);
        add(std::to_string(r.level_));
        add(comparisonName(r.conflict_));
        add(r.delta_ ? "delta" : "whole");
        add(r.proxy_type_);
        for (auto& p : r.paths_)
            add(p);
        r.resume_fingerprint_ = sha.digest();
        if (r.previous_task_.empty())
            r.resume_id_ = repository::newTaskInstance();
        else
        {
            if (!validTaskId(r.previous_task_))
                throw std::invalid_argument("Invalid previous task");
            auto check = [&]
            {
                auto row = store_->find(owner, r.previous_task_, timestamp());
                if (!row || row->info_.resume_id_.empty() ||
                    row->info_.resume_fingerprint_ != r.resume_fingerprint_ ||
                    row->phase_ != repository::TaskPhase::finished ||
                    (row->info_.state_ != TaskState::stopped &&
                     row->info_.state_ != TaskState::failed) ||
                    row->info_.published_.value_or(0))
                    throw std::invalid_argument("Invalid archive resume task");
                if (!r.limit_)
                    r.limit_ = row->info_.limit_;
                return row->info_.resume_id_;
            };
            r.resume_id_ = co_await work::run(workers_, work::WorkKind::file, check);
        }
        r.resume_owner_ = owner;
        r.archive_store_ = incremental_.store_;
    }
    auto TransferTaskService::start(std::int64_t owner, TaskRequest request)
        -> cobalt::task<TaskResult>
    {
        if (request.pull_port_ && request.links_ != utils::compression::ArchiveLinks::off &&
            !allow_archive_links_)
            co_return std::unexpected(TaskError::invalid);
        if (!validTaskId(request.id_) || !request.validArchiveTree())
            co_return std::unexpected(TaskError::invalid);
        auto name = normalizedTaskName(request.display_name_);
        if (!name)
            co_return std::unexpected(TaskError::invalid);
        request.display_name_.clear();
        const Key key{owner, request.id_};
        const auto kind = request.kind_;
        const auto protocol = request.peer_protocol_;
        const auto conflict = request.conflict_;
        const bool grpc = protocol == PeerProtocol::grpc;
        const bool pull = request.pull_port_.has_value();
        const bool local = kind == TaskKind::download_and_extract && !pull &&
                           request.source_.find("://") == std::string::npos;
        const auto proxy_type = request.proxy_type_;
        const auto hello = request.hello_bytes_.value_or(hello_bytes_);
        const bool routed = !proxy_type.empty() || request.hello_bytes_ || hello;
        const bool verified = request.verified_https_port_.has_value();
        if (request.delta_ &&
            (!request.incremental_ ||
             conflict != utils::compression::ArchiveConflictPolicy::overwrite_if_different))
            co_return std::unexpected(TaskError::invalid);
        if (request.incremental_ && (!comparesExisting(conflict) ||
                                     request.links_ != utils::compression::ArchiveLinks::off ||
                                     !utils::compression::supportsIncremental(request.method_) ||
                                     !request.codec_.empty() || (!pull && !verified && !grpc) ||
                                     request.java_compatible_ || !request.expected_.empty()))
            co_return std::unexpected(TaskError::invalid);
        if (request.java_compatible_ && (kind != TaskKind::batch_upload || verified || grpc))
            co_return std::unexpected(TaskError::invalid);
        if (verified && (kind != TaskKind::batch_upload || grpc || request.peer_grpc_port_))
            co_return std::unexpected(TaskError::invalid);
        if (pull && (kind != TaskKind::download_and_extract || !request.source_.empty() ||
                     request.peer_grpc_port_))
            co_return std::unexpected(TaskError::invalid);
        if (!request.hello_bytes_)
            request.hello_bytes_ = hello_bytes_;
        if (!pull && ((grpc && kind != TaskKind::batch_upload) ||
                      (!grpc && !verified &&
                       (conflict != utils::compression::ArchiveConflictPolicy::error ||
                        request.peer_grpc_port_))))
            co_return std::unexpected(TaskError::invalid);

        try
        {
            co_await prepareResume(owner, request);
        }
        catch (const std::exception&)
        {
            co_return std::unexpected(TaskError::invalid);
        }
        const auto resumeId = request.resume_id_, previousTask = request.previous_task_,
                   fingerprint = request.resume_fingerprint_;
        const auto rate = request.limit_.value_or(0);
        if (rate > max_rate || (rate && local))
            co_return std::unexpected(TaskError::invalid);
        Operation op;
        try
        {
            const Prepare* prepare = &prepare_;
            if (pull)
                prepare = grpc ? &grpc_pull_ : &pull_;
            else if (kind == TaskKind::batch_upload)
            {
                switch (request.uploadMode())
                {
                case UploadMode::verified_https:
                    prepare = &verified_https_upload_;
                    break;
                case UploadMode::grpc:
                    prepare = &grpc_upload_;
                    break;
                case UploadMode::legacy_https:
                    break;
                }
            }
            if (!*prepare)
                co_return std::unexpected(TaskError::invalid);
            op = (*prepare)(std::move(request));
        }
        catch (const std::exception&)
        {
            co_return std::unexpected(TaskError::invalid);
        }
        if (!op)
            co_return std::unexpected(TaskError::invalid);
        const auto instance_id = repository::newTaskInstance();
        auto session = std::make_shared<TaskSession>();
        session->local_ = local;
        session->policy_->rate_ = rate;
        auto accept = [&]() -> TaskResult
        {
            if (draining_)
                return std::unexpected(TaskError::draining);
            if (storage_failed_)
                return std::unexpected(TaskError::unavailable);
            if (entries_.contains(key) || checking_.contains(key) ||
                store_->find(owner, key.second, timestamp()))
                return std::unexpected(TaskError::duplicate);
            // Bound command storage before the worker lane admits the job.
            const auto limit = kind == TaskKind::batch_upload ? upload_limit_ : extraction_limit_;
            if (std::ranges::count_if(
                    entries_, [&](const auto& p)
                    { return p.second.session_ && p.second.info_.kind_ == kind; }) >= limit)
                return std::unexpected(TaskError::busy);
            auto& record = entries_[key];
            record.session_ = session;
            record.info_.id_ = key.second;
            record.info_.limit_ = rate;
            record.info_.limit_version_ = rate ? 1 : 0;
            record.info_.resume_id_ = resumeId;
            record.info_.previous_task_ = previousTask;
            record.info_.resume_fingerprint_ = fingerprint;
            record.info_.instance_id_ = instance_id;
            record.info_.display_name_ = std::move(*name);
            record.info_.name_version_ = record.info_.display_name_.empty() ? 0 : 1;
            record.info_.kind_ = kind;
            if (routed)
            {
                record.info_.proxy_type_ = proxy_type;
                record.info_.hello_bytes_ = hello;
            }
            if (kind == TaskKind::batch_upload)
                record.info_.peer_protocol_ = protocol;
            if (pull)
                record.info_.pull_protocol_ = protocol;
            record.info_.conflict_ = conflict;
            record.info_.verified_https_ = verified;
            record.info_.created_ = timestamp();
            return record.info_;
        };
        // After reservation, finish registration even when the control connection disappears.
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        auto result = co_await asio::post(std::move(accept), registry_, cobalt::use_op);
        if (!result)
            co_return result;
        Row row;
        row.owner_ = owner;
        row.info_ = *result;
        auto insert = [&] { return store_->insert(row); };
        try
        {
            bool added;
            if (store_->capabilities().inline_access_)
                added = insert();
            else
                added = co_await work::run(workers_, work::WorkKind::file, insert);
            if (!added)
                result = std::unexpected(TaskError::duplicate);
        }
        catch (const work::WorkException& e)
        {
            result = std::unexpected(e.code() == work::WorkError::busy ? TaskError::busy
                                                                       : TaskError::draining);
        }
        catch (const std::exception&)
        {
            result = std::unexpected(TaskError::unavailable);
        }
        if (!result)
        {
            auto release = [&] { return entries_.erase(key); };
            co_await asio::post(std::move(release), registry_, cobalt::use_op);
            co_return result;
        }
        observer_.changed(owner);
        auto strand = asio::make_strand(executor_);
        asio::post(strand,
                   [this, strand, row = std::move(row), session, op = std::move(op)]() mutable
                   {
                       cobalt::spawn(strand, execute(std::move(row), session, std::move(op)),
                                     asio::detached);
                   });
        co_return result;
    }

    auto TransferTaskService::execute(Row row, std::shared_ptr<TaskSession> session, Operation op)
        -> cobalt::task<void>
    {
        using enum TaskState;
        const Key key{row.owner_, row.info_.id_};
        const auto kind = row.info_.kind_;
        auto result = failed;
        std::string error;
        std::shared_ptr<work::detail::Activity> admitted, active;
        bool writing = false;
        try
        {
            admitted = workers_.admit(co_await cobalt::this_coro::executor);
            active = workers_.trackTransfer();
            auto permit = co_await workers_.acquire(kind == TaskKind::batch_upload
                                                        ? work::WorkKind::upload
                                                        : work::WorkKind::extraction,
                                                    session->stop_.get_token());
            if (!session->local_)
            {
                auto flow =
                    admit(workers_.transfers_, row.owner_,
                          kind == TaskKind::batch_upload ? Direction::send : Direction::receive,
                          session->policy_);
                if (!flow)
                    throw work::WorkException(work::WorkError::busy);
                session->flow_ = std::move(*flow);
            }
            row.info_.started_ = timestamp();
            row.info_.state_ = running;
            row.phase_ = repository::TaskPhase::executing;
            writing = true;
            co_await save(row);
            writing = false;
            auto begin = [&]
            {
                if (session->stop_.stop_requested() || draining_)
                    return false;
                auto& info = entries_.at(key).info_;
                info.started_ = row.info_.started_;
                info.state_ = running;
                observer_.changed(row.owner_);
                return true;
            };
            if (co_await asio::post(std::move(begin), registry_, cobalt::use_op))
            {
                session->prepare_commit_ = [&](const ArchiveReceipt& expected) -> cobalt::task<void>
                {
                    writing = true;
                    co_await checkpoint(row, *session, expected);
                    writing = false;
                };
                co_await op(session, permit);
                result = succeeded;
            }
            else
                result = stopped;
        }
        catch (const work::WorkException& e)
        {
            if (e.code() == work::WorkError::busy)
                error = "BUSY";
            else
                result = stopped;
        }
        catch (const std::exception& e)
        {
            if (writing)
                error = "HISTORY_UNAVAILABLE";
            else if (session->published_)
                error =
                    kind == TaskKind::batch_upload ? "PARTIAL_PUBLICATION" : "PARTIAL_EXTRACTION";
            else if (session->digest_mismatch_)
                error = "DIGEST_MISMATCH";
            else if (utils::compression::comparisonError(e.what()))
                error = e.what();
            else if (session->rejected_)
                error = "PEER_REJECTED";
            else if (session->sending_end_ && !session->confirmed_)
            {
                result = uncertain;
                error =
                    session->publication_uncertain_ ? "PUBLICATION_UNCERTAIN" : "RECEIPT_UNKNOWN";
            }
            else if (session->stop_.stop_requested())
                result = stopped;
            else
                error = kind == TaskKind::batch_upload ? "UPLOAD_FAILED" : "EXTRACTION_FAILED";
        }
        catch (...)
        {
            error = "INTERNAL";
        }
        // Never retain the command (URL, peer credentials or proxy) in history.
        op = {};
        session->prepare_commit_ = {};
        auto finish = [&]
        {
            auto& record = entries_.at(key);
            sample(record);
            auto info = record.info_;
            if (session->receipt_)
            {
                if (info.pull_protocol_)
                {
                    info.digest_verified_ = session->digest_verified_;
                    info.transferred_ = session->receipt_->archive_size_;
                    info.processed_ = session->receipt_->extracted_size_;
                    info.files_ = session->receipt_->files_;
                }
                else
                    info.received_ = session->receipt_->files_;
                info.receipt_ = std::move(session->receipt_);
            }
            if (session->check_)
            {
                info.receipt_id_ = session->check_->id_;
                info.recovered_ = session->recovered_;
            }
            info.published_ = session->published_;
            info.delta_phase_.clear();
            info.rate_limited_ = false;
            info.effective_limit_ = 0;
            info.throttle_wait_ms_ = 0;
            info.finished_ = timestamp();
            info.skipping_.reset();
            info.compared_.reset();
            info.state_ = result;
            info.can_resume_ = !info.resume_id_.empty() &&
                               (result == TaskState::failed || result == TaskState::stopped) &&
                               !info.published_.value_or(0);

            info.error_ = std::move(error);
            return info;
        };
        row.info_ = co_await asio::post(std::move(finish), registry_, cobalt::use_op);
        row.phase_ = repository::TaskPhase::finished;
        row.expires_ = row.info_.finished_ + repository::task_retention_seconds * 1000LL;
        if (result != uncertain)
            row.check_.reset();
        bool saved = false;
        try
        {
            co_await save(row);
            saved = true;
        }
        catch (const std::exception&)
        {
            // Leave the last durable boundary intact. Never claim a failed publish or retry it.
        }
        auto release = [&]
        {
            if (!saved)
                storage_failed_ = true;
            // A commit can also evict a different owner's oldest history item.
            observer_.changed();
            return entries_.erase(key);
        };
        co_await asio::post(std::move(release), registry_, cobalt::use_op);
    }

    void TransferTaskService::cancel(Record& record)
    {
        if (!record.session_ || record.info_.state_ == TaskState::stopping)
            return;
        record.info_.state_ = TaskState::stopping;
        record.session_->stop_.request_stop();
    }

    auto TransferTaskService::snapshot(const Row& row) -> TaskSnapshot
    {
        const auto& info = row.info_;
        if (row.phase_ != repository::TaskPhase::finished)
        {
            auto it = entries_.find({row.owner_, info.id_});
            if (it != entries_.end())
            {
                sample(it->second);
                auto out = it->second.info_;
                out.display_name_ = info.display_name_;
                out.name_version_ = info.name_version_;
                out.limit_ = info.limit_;
                out.limit_version_ = info.limit_version_;
                return out;
            }
            // A terminal transaction failed. Do not expose the earlier active row as live.
            auto out = info;
            out.state_ = TaskState::uncertain;
            out.error_ = "HISTORY_UNAVAILABLE";
            out.can_verify_ = false;
            out.progress_incomplete_ = row.phase_ != repository::TaskPhase::commit_ready;
            return out;
        }
        auto out = info;
        out.can_verify_ =
            row.check_ &&
            (info.peer_protocol_ == PeerProtocol::grpc ? lookups_.grpc_ : lookups_.https_);
        return out;
    }

    auto TransferTaskService::status(std::int64_t owner, std::string id, bool stop)
        -> cobalt::task<TaskResult>
    {
        if (!validTaskId(id))
            co_return std::unexpected(TaskError::invalid);
        auto lookup = [&]() -> TaskResult
        {
            auto row = store_->find(owner, id, timestamp());
            if (!row)
                return std::unexpected(TaskError::missing);
            if (stop && row->phase_ != repository::TaskPhase::finished)
                if (auto it = entries_.find({owner, id}); it != entries_.end())
                {
                    cancel(it->second);
                    observer_.changed(owner);
                }
            return snapshot(*row);
        };
        co_return co_await asio::post(std::move(lookup), registry_, cobalt::use_op);
    }

    auto TransferTaskService::readList(std::int64_t owner) -> TaskView
    {
        TaskView out;
        for (const auto& row : store_->list(owner, timestamp()))
            out.push_back(snapshot(row));
        return out;
    }

    auto TransferTaskService::list(std::int64_t owner) -> cobalt::task<std::vector<TaskSnapshot>>
    {
        auto read = [&] { return readList(owner); };
        co_return co_await asio::post(std::move(read), registry_, cobalt::use_op);
    }

    auto TransferTaskService::verify(std::int64_t owner, TaskRequest request, std::stop_token stop)
        -> cobalt::task<TaskResult>
    {
        if (!validTaskId(request.id_) || request.receipt_id_.size() != 16 ||
            request.token_.empty() ||
            !std::ranges::all_of(request.token_, [](unsigned char c) { return c > 32 && c < 127; }))
            co_return std::unexpected(TaskError::invalid);
        const Key key{owner, request.id_};
        ArchiveCheck check;
        std::optional<Row> row;
        auto begin = [&]() -> std::optional<TaskError>
        {
            row = store_->find(owner, request.id_, timestamp());
            if (!row)
                return TaskError::missing;
            if (draining_)
                return TaskError::draining;
            if (checking_.contains(key))
                return TaskError::busy;
            const auto& info = row->info_;
            if (!row->check_ || info.state_ != TaskState::uncertain ||
                request.receipt_id_ != info.receipt_id_ || !info.peer_protocol_)
                return TaskError::invalid;
            const auto protocol = *info.peer_protocol_;
            const auto port = row->check_->port_;
            const auto host = boost::urls::parse_authority(request.host_);
            if (!host || host->has_userinfo() || (host->has_port() && !host->port_number()) ||
                (protocol == PeerProtocol::https &&
                 (host->has_port() ? host->port_number() : 443) != port) ||
                peerDigest(host->encoded_host(), request.username_, protocol, port) !=
                    row->check_->fingerprint_)
                return TaskError::invalid;
            check.id_ = info.receipt_id_;
            check.expected_ = row->check_->expected_;
            check.peer_.server_ = "https://" + std::string(host->encoded_host());
            check.peer_.username_ = request.username_;
            check.peer_.trust_ = lookups_.trust_;
            if (!info.proxy_type_.empty() && request.proxy_type_.empty())
                return TaskError::invalid;
            if (!request.hello_bytes_)
                request.hello_bytes_ = info.hello_bytes_;
            try
            {
                if (!request.hello_bytes_)
                    request.hello_bytes_ = hello_bytes_;
                check.peer_.outbound_ = request.outbound();
            }
            catch (const std::invalid_argument&)
            {
                return TaskError::invalid;
            }
            check.peer_.mode_ = client::ResumeMode::off;
            if (protocol == PeerProtocol::grpc)
            {
                check.peer_.protocol_ = client::Protocol::grpc;
                check.peer_.grpc_port_ = port;
                check.lookup_ = lookups_.grpc_;
            }
            else
            {
                check.peer_.server_ += ":" + std::to_string(port);
                check.lookup_ = lookups_.https_;
            }
            if (!check.lookup_)
                return TaskError::unavailable;
            checking_.insert(key);
            return {};
        };
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        auto error = co_await asio::post(std::move(begin), registry_, cobalt::use_op);
        if (error)
            co_return std::unexpected(*error);

        std::optional<ArchiveStatus> response;
        try
        {
            response = co_await check.query(request.token_, stop, false);
        }
        catch (const std::exception&)
        {
        }
        request.token_.clear();
        bool failed = false;
        if (response && row->expires_ > timestamp())
        {
            auto& info = row->info_;
            if (response->state_ == ReceiptState::in_doubt)
                info.error_ = "PUBLICATION_UNCERTAIN";
            else
            {
                if (response->receipt_)
                {
                    info.received_ = response->receipt_->files_;
                    info.receipt_ = std::move(response->receipt_);
                    info.error_.clear();
                    info.state_ = TaskState::succeeded;
                }
                else
                {
                    info.error_ = response->published_          ? "PARTIAL_PUBLICATION"
                                  : !response->failure_.empty() ? response->failure_
                                                                : "PEER_REJECTED";
                    if (response->published_)
                        info.published_ = response->published_;
                    info.state_ = TaskState::failed;
                }
                info.recovered_ = true;
                row->check_.reset();
            }
            try
            {
                co_await save(*row);
            }
            catch (const std::exception&)
            {
                failed = true;
            }
        }
        auto finish = [&]() -> TaskResult
        {
            checking_.erase(key);
            observer_.changed();
            auto current = store_->find(owner, request.id_, timestamp());
            if (!current || current->sequence_ != row->sequence_)
                return std::unexpected(TaskError::missing);
            if (failed)
                return std::unexpected(TaskError::unavailable);
            return snapshot(*current);
        };
        co_return co_await asio::post(std::move(finish), registry_, cobalt::use_op);
    }

    void TransferTaskService::beginDrain()
    {
        integrity_.drain();
        sessions_.drain();
        incremental_.drain();
        draining_ = true;
        asio::post(registry_,
                   [this]
                   {
                       for (auto& entry : entries_)
                           cancel(entry.second);
                   });
    }
} // namespace netdisk::service::transfer
