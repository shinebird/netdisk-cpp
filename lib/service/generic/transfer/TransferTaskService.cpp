#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"

#include <algorithm>
#include <exception>

#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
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
    } // namespace

    TransferTaskService::TransferTaskService(asio::any_io_executor executor,
                                             work::WorkManager& workers,
                                             const work::WorkOptions& options, Prepare prepare,
                                             Prepare grpc_upload, Prepare pull, Prepare grpc_pull,
                                             Prepare verified_https_upload)
        : executor_(std::move(executor)), registry_(asio::make_strand(executor_)),
          workers_(workers), upload_limit_(options.upload_threads_ + 4),
          extraction_limit_(options.extraction_threads_ + 4), expiry_(registry_),
          prepare_(std::move(prepare)), grpc_upload_(std::move(grpc_upload)),
          pull_(std::move(pull)), grpc_pull_(std::move(grpc_pull)),
          verified_https_upload_(std::move(verified_https_upload))
    {
    }

    // Expiry is checked on every access. Only terminal entries count against history limits.
    void TransferTaskService::prune(std::int64_t owner)
    {
        constexpr auto retention = std::chrono::hours(24);
        const auto cutoff = Clock::now() - retention;
        auto first = entries_.end(), personal = entries_.end();
        std::size_t all{}, user{};
        for (auto it = entries_.begin(); it != entries_.end();)
        {
            auto& record = it->second;
            if (record.session_)
            {
                ++it;
                continue;
            }
            if (record.ended_ <= cutoff)
            {
                it = entries_.erase(it);
                continue;
            }
            ++all;
            if (first == entries_.end() || record.ended_ < first->second.ended_)
                first = it;
            if (it->first.first == owner)
            {
                ++user;
                if (personal == entries_.end() || record.ended_ < personal->second.ended_)
                    personal = it;
            }
            ++it;
        }
        // Keep one alarm per server, including when no clients are polling.
        if (!scheduled_ && !draining_ && first != entries_.end())
        {
            expiry_.expires_at(first->second.ended_ + retention);
            expiry_.async_wait(
                [this](boost::system::error_code error)
                {
                    scheduled_ = false;
                    if (!error)
                        prune(0);
                });
            scheduled_ = true;
        }
        // Each completion adds at most one entry and both limits were satisfied before it.
        if (user > 100)
            entries_.erase(personal);
        else if (all > 1000)
            entries_.erase(first);
    }

    void TransferTaskService::sample(Record& record)
    {
        if (!record.session_)
            return;
        auto& in = *record.session_;
        auto& out = record.info_;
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
        out.transferred_ = upload ? in.total_.load() : in.extra_bytes_.load();
        out.processed_ = upload ? in.extra_bytes_.load() : in.total_.load();
        if (auto total = in.count_.load(); total >= 0)
            out.count_ = total;
        if (auto received = in.received_.load(); received > 0)
            out.received_ = received;
    }

    auto TransferTaskService::start(std::int64_t owner, TaskRequest request)
        -> cobalt::task<TaskResult>
    {
        if (!validTaskId(request.id_))
            co_return std::unexpected(TaskError::invalid);
        const Key key{owner, request.id_};
        const auto kind = request.kind_;
        const auto protocol = request.peer_protocol_;
        const bool confirmed = request.confirmed_;
        const bool grpc = protocol == PeerProtocol::grpc;
        const bool pull = request.pull_port_.has_value();
        const bool verified = request.verified_https_port_.has_value();
        if (request.java_compatible_ && (kind != TaskKind::batch_upload || verified || grpc))
            co_return std::unexpected(TaskError::invalid);
        if (verified && (kind != TaskKind::batch_upload || grpc || request.peer_grpc_port_))
            co_return std::unexpected(TaskError::invalid);
        if (pull && (kind != TaskKind::download_and_extract || !request.source_.empty() ||
                     request.peer_grpc_port_))
            co_return std::unexpected(TaskError::invalid);
        if ((grpc || pull || verified) &&
            (!request.proxy_type_.empty() || !request.proxy_host_.empty() || request.proxy_port_ ||
             !request.proxy_username_.empty() || !request.proxy_password_.empty()))
            co_return std::unexpected(TaskError::invalid);
        if (!pull && ((grpc && kind != TaskKind::batch_upload) ||
                      (!grpc && !verified && (confirmed || request.peer_grpc_port_))))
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
        auto accept = [&]() -> TaskResult
        {
            if (draining_)
                return std::unexpected(TaskError::draining);
            prune(owner);
            if (entries_.contains(key))
                return std::unexpected(TaskError::duplicate);
            // Bound command storage before the worker lane admits the job.
            const auto limit = kind == TaskKind::batch_upload ? upload_limit_ : extraction_limit_;
            if (std::ranges::count_if(
                    entries_, [&](const auto& p)
                    { return p.second.session_ && p.second.info_.kind_ == kind; }) >= limit)
                return std::unexpected(TaskError::busy);
            auto session = std::make_shared<TaskSession>();
            auto& record = entries_[key];
            record.session_ = session;
            record.sequence_ = ++sequence_;
            record.info_.id_ = key.second;
            record.info_.kind_ = kind;
            if (kind == TaskKind::batch_upload)
                record.info_.peer_protocol_ = protocol;
            if (pull)
                record.info_.pull_protocol_ = protocol;
            record.info_.confirmed_ = confirmed;
            record.info_.verified_https_ = verified;
            record.info_.created_ = timestamp();
            auto strand = asio::make_strand(executor_);
            asio::post(strand,
                       [this, strand, key, session, kind, op = std::move(op)]() mutable
                       {
                           cobalt::spawn(strand, execute(key, session, kind, std::move(op)),
                                         asio::detached);
                       });
            return record.info_;
        };
        co_return co_await asio::post(std::move(accept), registry_, cobalt::use_op);
    }

    auto TransferTaskService::execute(Key key, std::shared_ptr<TaskSession> session, TaskKind kind,
                                      Operation op) -> cobalt::task<void>
    {
        using enum TaskState;
        auto result = failed;
        std::string error;
        try
        {
            auto admitted = workers_.admit(co_await cobalt::this_coro::executor);
            auto active = workers_.trackTransfer();
            auto permit = co_await workers_.acquire(kind == TaskKind::batch_upload
                                                        ? work::WorkKind::upload
                                                        : work::WorkKind::extraction,
                                                    session->stop_.get_token());
            auto begin = [&]
            {
                if (session->stop_.stop_requested() || draining_)
                    return false;
                auto& info = entries_.at(key).info_;
                info.started_ = timestamp();
                info.state_ = running;
                return true;
            };
            if (co_await asio::post(std::move(begin), registry_, cobalt::use_op))
            {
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
        catch (const std::exception&)
        {
            if (session->published_)
                error =
                    kind == TaskKind::batch_upload ? "PARTIAL_PUBLICATION" : "PARTIAL_EXTRACTION";
            else if (session->digest_mismatch_)
                error = "DIGEST_MISMATCH";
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
        auto finish = [&]
        {
            auto& record = entries_.at(key);
            sample(record);
            if (session->receipt_)
            {
                if (record.info_.pull_protocol_)
                {
                    record.info_.digest_verified_ = session->digest_verified_;
                    record.info_.transferred_ = session->receipt_->archive_size_;
                    record.info_.processed_ = session->receipt_->extracted_size_;
                    record.info_.files_ = session->receipt_->files_;
                }
                else
                    record.info_.received_ = session->receipt_->files_;
                record.info_.receipt_ = std::move(session->receipt_);
            }
            if (session->check_)
            {
                record.info_.receipt_id_ = session->check_->id_;
                record.info_.recovered_ = session->recovered_;
                if (result == uncertain && session->check_->expected_)
                    record.check_ = std::move(session->check_);
            }
            record.info_.published_ = session->published_;
            record.info_.finished_ = timestamp();
            record.info_.state_ = result;
            record.info_.error_ = std::move(error);
            record.ended_ = Clock::now();
            record.session_.reset();
            prune(key.first);
            return true;
        };
        co_await asio::post(std::move(finish), registry_, cobalt::use_op);
    }

    void TransferTaskService::cancel(Record& record)
    {
        if (!record.session_ || record.info_.state_ == TaskState::stopping)
            return;
        record.info_.state_ = TaskState::stopping;
        record.session_->stop_.request_stop();
    }

    auto TransferTaskService::status(std::int64_t owner, std::string id, bool stop)
        -> cobalt::task<TaskResult>
    {
        if (!validTaskId(id))
            co_return std::unexpected(TaskError::invalid);
        auto lookup = [&]() -> TaskResult
        {
            prune(owner);
            auto it = entries_.find({owner, id});
            if (it == entries_.end())
                return std::unexpected(TaskError::missing);
            if (stop)
                cancel(it->second);
            sample(it->second);
            return it->second.info_;
        };
        co_return co_await asio::post(std::move(lookup), registry_, cobalt::use_op);
    }

    auto TransferTaskService::list(std::int64_t owner) -> cobalt::task<std::vector<TaskSnapshot>>
    {
        auto read = [&]
        {
            prune(owner);
            std::vector<Record*> found;
            for (auto& [key, record] : entries_)
                if (key.first == owner)
                    found.push_back(&record);
            std::ranges::sort(found, std::greater{}, &Record::sequence_);
            std::vector<TaskSnapshot> out;
            for (auto* record : found)
            {
                sample(*record);
                out.push_back(record->info_);
            }
            return out;
        };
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
        std::shared_ptr<ArchiveCheck> check;
        auto begin = [&]() -> std::optional<TaskError>
        {
            prune(owner);
            auto it = entries_.find(key);
            if (it == entries_.end())
                return TaskError::missing;
            auto& record = it->second;
            if (draining_)
                return TaskError::draining;
            if (record.checking_)
                return TaskError::busy;
            if (!record.check_ || request.receipt_id_ != record.info_.receipt_id_)
                return TaskError::invalid;
            const auto& options = record.check_->peer_;
            const auto original = boost::urls::parse_uri(options.server_).value();
            const auto host = boost::urls::parse_authority(request.host_);
            if (!host || host->has_userinfo() || host->encoded_host() != original.encoded_host() ||
                (host->has_port() && !host->port_number()) ||
                (options.protocol_ == client::Protocol::http &&
                 (host->has_port() ? host->port_number() : 443) !=
                     (original.has_port() ? original.port_number() : 443)) ||
                request.username_ != options.username_)
                return TaskError::invalid;
            check = record.check_;
            record.checking_ = true;
            return {};
        };
        auto error = co_await asio::post(std::move(begin), registry_, cobalt::use_op);
        if (error)
            co_return std::unexpected(*error);

        // Never retain a login token. Only the original data endpoint can be queried.
        std::optional<ArchiveStatus> response;
        try
        {
            response = co_await check->query(request.token_, stop, false);
        }
        catch (const std::exception&)
        {
        }
        request.token_.clear();
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        auto finish = [&]() -> TaskResult
        {
            prune(owner);
            auto it = entries_.find(key);
            if (it == entries_.end() || it->second.check_ != check)
                return std::unexpected(TaskError::missing);
            auto& record = it->second;
            record.checking_ = false;
            auto& info = record.info_;
            if (!response)
                return info;
            if (response->state_ == ReceiptState::in_doubt)
            {
                info.error_ = "PUBLICATION_UNCERTAIN";
                return info;
            }
            if (response->receipt_)
            {
                info.received_ = response->receipt_->files_;
                info.receipt_ = std::move(response->receipt_);
                info.error_.clear();
                info.state_ = TaskState::succeeded;
            }
            else
            {
                info.error_ = response->published_ ? "PARTIAL_PUBLICATION" : "PEER_REJECTED";
                if (response->published_)
                    info.published_ = response->published_;
                info.state_ = TaskState::failed;
            }
            info.recovered_ = true;
            record.check_.reset();
            return info;
        };
        co_return co_await asio::post(std::move(finish), registry_, cobalt::use_op);
    }

    void TransferTaskService::beginDrain()
    {
        draining_ = true;
        asio::post(registry_,
                   [this]
                   {
                       expiry_.cancel();
                       for (auto& entry : entries_)
                           cancel(entry.second);
                   });
    }
} // namespace netdisk::service::transfer
