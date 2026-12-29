#include "netdisk-cpp/service/generic/transfer/UploadTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::transfer
{
    namespace
    {
        namespace asio = boost::asio;
        namespace work = core::work;
        namespace cobalt = boost::cobalt;
        using client::Action;
        using client::Result;

        void require(bool ok, const char* message)
        {
            if (!ok)
                throw std::runtime_error(message);
        }
        void validate(const LocalUpload& task, const Reply& reply)
        {
            require(reply.id_.size() == 16 && (task.id_.empty() || task.id_ == reply.id_) &&
                        task.directory_ == reply.directory_ && task.name_ == reply.name_ &&
                        task.size_ == reply.size_ && reply.offset_ <= task.size_ &&
                        reply.prefix_.size() == 32 && reply.delta_.enabled_ == task.delta_ &&
                        (!task.delta_ ||
                         (reply.delta_.reused_ <= reply.offset_ &&
                          reply.delta_.literal_ == reply.offset_ - reply.delta_.reused_)),
                    "Mismatched upload status");
        }
        auto result(const LocalUpload& t, const Reply& r) -> Result
        {
            return {r.state_,       t.task_,   hex(r.id_), t.directory_, t.name_,
                    hex(r.digest_), r.offset_, t.size_,    r.committed_, r.delta_};
        }
        void openSource(Transfer& x, const std::filesystem::path& path, bool fresh)
        {
            auto& t = x.task_;
            x.source_ = std::make_unique<UploadSource>(path);
            if (!fresh)
            {
                require(t.size_ == x.source_->size(), "Source size changed");
                if (!t.identity_.empty())
                    require(t.identity_ == x.source_->identity(),
                            "Source identity or timestamp changed");
                else
                    require(pathText(path.filename()) == t.name_, "Select the original file");
            }
            t.size_ = x.source_->size();
            t.identity_ = x.source_->identity();
            t.source_ = pathText(std::filesystem::absolute(path));
        }
        auto prepareDelta(Transport transport, Transfer& x, const Reply& status)
            -> cobalt::task<void>
        {
            namespace delta = utils::delta;
            if (!x.plan_)
            {
                if (status.delta_.fallback_)
                    x.plan_.emplace();
                else
                {
                    x.progress("signing", status.offset_, status.offset_);
                    std::string signatures;
                    std::uint64_t basis{}, blocks{};
                    do
                    {
                        x.first_block_ =
                            static_cast<unsigned>(signatures.size() / delta::signature_bytes);
                        auto page = co_await transport->exchange(Operation::signatures, x);
                        require(page.size_ >= delta::min_size && page.size_ <= delta::max_size &&
                                    (!basis || basis == page.size_),
                                "Invalid basis");
                        basis = page.size_;
                        blocks = (basis - 1) / delta::blockSize(basis) + 1;
                        require(page.signatures_.size() ==
                                    std::min<std::uint64_t>(delta::page_blocks,
                                                            blocks - x.first_block_) *
                                        delta::signature_bytes,
                                "Invalid signature page");
                        if (x.options_.flow_.limited())
                            co_await x.options_.flow_.consume(page.signatures_.size(),
                                                              x.options_.stop_);
                        signatures += page.signatures_;
                    }
                    while (signatures.size() < blocks * delta::signature_bytes);
                    x.progress("matching", status.offset_, status.offset_);
                    auto match = [&]
                    { return x.source_->match(basis, signatures, x.options_.stop_); };
                    x.plan_ = co_await work::run(x.workers_, work::WorkKind::file, match,
                                                 x.options_.stop_);
                    if (!x.plan_->ops_.empty())
                        x.cursor_ = std::make_unique<delta::DeltaCursor>(*x.plan_);
                }
            }
            if (status.offset_)
                require(x.plan_->digest_ == status.delta_.digest_ &&
                            status.delta_.fallback_ == !x.cursor_,
                        "Delta source changed");
            auto at = x.source_->offset();
            auto left = x.source_->data().size();
            x.slices_.clear();
            if (x.cursor_)
                x.cursor_->seek(at);
            while (left)
            {
                auto n = std::min<std::uint64_t>(left, x.chunk_);
                auto slice =
                    x.cursor_ ? x.cursor_->next(n).value() : delta::DeltaSlice{false, at, at, n};
                x.slices_.push_back(slice);
                at += slice.length_;
                left -= slice.length_;
            }
        }
        auto delay(unsigned ms) -> cobalt::task<void>
        {
            boost::asio::steady_timer timer(co_await cobalt::this_coro::executor,
                                            std::chrono::milliseconds(ms));
            co_await timer.async_wait(cobalt::use_op);
        }
    } // namespace
    void Transfer::progress(const std::string& phase, std::uint64_t sent,
                            std::uint64_t confirmed) const
    {
        if (options_.progress_)
        {
            client::Progress p{phase, task_.task_, task_.name_, sent, confirmed, task_.size_};
            p.delta_ = progress_delta_;
            options_.progress_(p);
        }
    }
    void Transfer::check() const
    {
        if (options_.stop_.stop_requested())
            throw std::runtime_error("Transfer stopped");
    }
    auto Transfer::read(std::size_t size) -> cobalt::task<std::string_view>
    {
        check();
        auto load = [&] { return source_->ordinary(size); };
        co_return co_await work::run(workers_, work::WorkKind::file, load, options_.stop_);
    }
    auto runUpload(Transport transport, Transfer& x, const client::Request& request)
        -> cobalt::task<Result>
    {
        const auto active = x.workers_.trackTransfer();
        const auto& options = x.options_;
        const auto stop = options.stop_;
        auto& t = x.task_;
        UploadJournal journal(options.state_dir_);
        const bool fresh = request.action_ == Action::upload;
        const bool external = !request.upload_id_.empty();
        const bool sending = fresh || request.action_ == Action::resume;
        require(fresh ? request.task_.empty() && !external : external != !request.task_.empty(),
                "Specify one task or remote ID");
        auto setup = [&]
        {
            if (!request.task_.empty())
            {
                t = journal.load(request.task_);
                require(t.server_ == options.server_ && t.username_ == options.username_,
                        "Wrong server or account");
                if (t.protocol_ == client::Protocol::grpc && options.protocol_ == t.protocol_)
                    require(t.grpc_port_ == options.grpc_port_, "Wrong gRPC port");
            }
            else
            {
                t.server_ = options.server_;
                t.username_ = options.username_;
                t.protocol_ = options.protocol_;
                t.grpc_port_ = options.grpc_port_;
                if (external)
                    t.id_ = binary(request.upload_id_, 16);
            }
            if (sending && options.limit_ && *options.limit_ != t.limit_)
            {
                t.limit_ = *options.limit_;
                if (!request.task_.empty())
                    journal.save(t);
            }
            if (fresh)
            {
                openSource(x, request.source_, true);
                t.name_ = pathText(request.source_.filename());
                t.directory_ = request.directory_;
                t.confirmed_ = request.confirmed_;
                t.delta_ = request.delta_;
                require(!t.directory_.empty(), "Destination required");
            }
        };
        co_await work::run(x.workers_, work::WorkKind::file, setup, stop);
        x.check();
        auto caps = co_await transport->exchange(Operation::capabilities, x);
        if (t.delta_)
            require(caps.supports_delta_ && caps.checkpoint_ &&
                        options.mode_ != client::ResumeMode::off,
                    "File delta unavailable");
        if (fresh && (options.mode_ == client::ResumeMode::off || !caps.checkpoint_))
        {
            require(options.mode_ != client::ResumeMode::required && caps.ordinary_,
                    "Resumable uploads unavailable");
            auto response = co_await transport->exchange(Operation::ordinary, x);
            require(response.size_ == t.size_, "Short ordinary upload");
            co_return result(t, response);
        }
        require(caps.checkpoint_ && caps.chunk_, "Resumable uploads unavailable");
        const bool same_family = (t.protocol_ == client::Protocol::grpc) ==
                                 (options.protocol_ == client::Protocol::grpc);
        require(same_family || caps.cross_, "Cross-protocol resume not enabled");
        x.chunk_ = std::min(chunk_bytes, caps.chunk_);
        x.stream_chunk_ =
            caps.stream_chunk_ ? std::min(stream_chunk_bytes, caps.stream_chunk_) : x.chunk_;
        x.prefix_digest_ = caps.prefix_digest_;
        x.stream_upload_ = caps.stream_upload_;
        const auto step = std::min(checkpoint_bytes, caps.checkpoint_);
        auto persist = [&] { journal.save(t); };
        auto erase = [&]
        {
            if (!t.task_.empty())
                journal.erase(t.task_);
        };
        if (fresh)
        {
            t.task_ = newTaskId();
            co_await work::run(x.workers_, work::WorkKind::file, persist, stop);
            x.progress("begin", 0, 0);
        }
        if (t.id_.empty() && request.action_ == Action::status)
            co_return Result{"BEGIN_PENDING", t.task_, {}, t.directory_, t.name_, {}, 0, t.size_};
        unsigned retries = 0, waits = 0;
        std::optional<Reply> current;
        for (;;)
        {
            x.check();
            unsigned sleep_ms = 0;
            std::exception_ptr rejected;
            try
            {
                if (!current)
                    current = co_await transport->exchange(
                        t.id_.empty() ? Operation::begin : Operation::status, x);
                auto& s = *current;
                if (external && t.name_.empty())
                {
                    t.name_ = s.name_;
                    t.directory_ = s.directory_;
                    t.size_ = s.size_;
                    t.delta_ = s.delta_.enabled_;
                    if (t.delta_)
                        require(caps.supports_delta_, "File delta unavailable");
                }
                validate(t, s);
                x.progress_delta_ = s.delta_;
                if (t.id_.empty())
                {
                    t.id_ = s.id_;
                    co_await work::run(x.workers_, work::WorkKind::file, persist, stop);
                }
                if (s.state_ == "COMMITTED")
                    require(s.committed_ > 0 && s.offset_ == t.size_ && s.digest_ == s.prefix_,
                            "Invalid stored receipt");
                if (request.action_ == Action::status)
                    co_return result(t, s);
                if (s.state_ == "ABORTED" || s.state_ == "EXPIRED")
                {
                    co_await work::run(x.workers_, work::WorkKind::file, erase);
                    if (request.action_ == Action::abort)
                        co_return result(t, s);
                    throw std::runtime_error("Upload aborted or expired");
                }
                if (s.state_ == "COMMITTED")
                {
                    if (sending)
                    {
                        require(!t.digest_.empty() && t.digest_ == s.digest_,
                                "Already committed; check receipt with status");
                    }
                    co_await work::run(x.workers_, work::WorkKind::file, erase);
                    co_return result(t, s);
                }
                if (s.state_ == "WRITING" || s.state_ == "VERIFYING" || s.state_ == "PUBLISHING")
                {
                    require(++waits <= 120, "Server still busy; check status later");
                    x.progress(s.state_, s.verified_, s.offset_);
                    current.reset();
                    co_await delay(std::min(1000U, waits * 200));
                    continue;
                }
                require(s.state_ == "OPEN" || s.state_ == "READY",
                        "Uncertain publication; check destination");
                require((s.state_ == "READY") == (s.offset_ == t.size_), "Invalid upload state");
                waits = 0;
                if (request.action_ == Action::abort)
                {
                    auto response = co_await transport->exchange(Operation::abort, x);
                    require(response.id_ == t.id_ && response.state_ == "ABORTED",
                            "Unconfirmed cancellation");
                    co_await work::run(x.workers_, work::WorkKind::file, erase);
                    co_return result(t, response);
                }
                if (t.digest_.empty())
                {
                    if (!x.source_ && s.offset_)
                        x.progress("checking", s.offset_, s.offset_);
                    auto prepare = [&]
                    {
                        if (!x.source_)
                            openSource(
                                x, request.source_.empty() ? localPath(t.source_) : request.source_,
                                false);
                        auto& source = *x.source_;
                        if (!source.part().empty() && s.offset_ > source.offset())
                            retries = 0;
                        source.restore(s.offset_, s.prefix_, stop);
                        source.check();
                        if (s.offset_ == t.size_)
                            t.digest_ = source.digest();
                        else
                            source.prepare(step, x.prefix_digest_);
                    };
                    co_await work::run(x.workers_, work::WorkKind::file, prepare, stop);
                    if (t.task_.empty())
                    {
                        t.task_ = newTaskId();
                        co_await work::run(x.workers_, work::WorkKind::file, persist, stop);
                    }
                    else if (!t.digest_.empty())
                        co_await work::run(x.workers_, work::WorkKind::file, persist, stop);
                }
                x.check();
                if (s.state_ == "READY")
                {
                    require(s.prefix_ == t.digest_, "Full file digest mismatch");
                    if (t.delta_ && !s.delta_.fallback_)
                        require(s.delta_.digest_ == t.digest_, "Delta source mismatch");
                    x.progress("commit", t.size_, t.size_);
                    auto receipt = co_await transport->exchange(Operation::commit, x);
                    require(receipt.delta_.enabled_ == t.delta_ &&
                                (!t.delta_ || (receipt.delta_.reused_ == s.delta_.reused_ &&
                                               receipt.delta_.literal_ == s.delta_.literal_)),
                            "Wrong delta receipt");
                    require(receipt.id_ == t.id_ && receipt.size_ == t.size_ &&
                                receipt.digest_ == t.digest_ && receipt.committed_ > 0,
                            "Invalid upload receipt");
                    co_await work::run(x.workers_, work::WorkKind::file, erase);
                    co_return result(t, receipt);
                }
                require(t.digest_.empty() && x.source_, "Unexpected server offset");
                if (t.delta_)
                    co_await prepareDelta(transport, x, s);
                const std::uint64_t cur_end = x.source_->offset() + x.source_->data().size();
                const bool streaming = !t.delta_ && x.prefix_digest_ && x.stream_upload_;
                const bool can_prefetch = !streaming && !t.delta_ && cur_end < t.size_ &&
                                          (t.size_ - cur_end) >= 64U * 1024U;
                struct PrefetchResult
                {
                        utils::Sha256 base_;
                        std::tuple<std::vector<char>, utils::Sha256, std::string> data_;
                        bool ok_{};
                };
                auto pre_res = std::make_shared<PrefetchResult>();
                std::optional<cobalt::promise<void>> pre_task;
                if (can_prefetch)
                {
                    pre_res->base_ = x.source_->cloneCandidate();
                    auto* src_ptr = x.source_.get();
                    const bool prefix_only = x.prefix_digest_;
                    const auto executor = co_await cobalt::this_coro::executor;
                    auto launch = [&](asio::executor_arg_t,
                                      cobalt::executor) -> cobalt::promise<void>
                    {
                        auto job = [src_ptr, cur_end, step, prefix_only, pre_res]()
                        {
                            pre_res->data_ = src_ptr->prefetchNext(
                                cur_end, step, std::move(pre_res->base_), prefix_only);
                            pre_res->ok_ = true;
                        };
                        try
                        {
                            co_await work::run(x.workers_, work::WorkKind::file, job, stop);
                        }
                        catch (...)
                        {
                            // Ignore prefetch errors; next iteration's prepare() will report any
                            // real source modification or read error on the critical path.
                        }
                    };
                    pre_task.emplace(launch(asio::executor_arg, executor));
                }
                std::exception_ptr ex_err;
                Reply next;
                try
                {
                    next = co_await transport->exchange(Operation::write, x);
                }
                catch (...)
                {
                    ex_err = std::current_exception();
                }
                if (pre_task)
                {
                    co_await *pre_task;
                    pre_task.reset();
                }
                if (ex_err)
                    std::rethrow_exception(ex_err);
                validate(t, next);
                x.progress_delta_ = next.delta_;
                if (next.offset_ == cur_end && !streaming)
                    x.source_->accept(next.offset_, next.prefix_);
                else if (streaming)
                {
                    if (next.offset_ == cur_end && !x.source_->part().empty())
                        x.source_->accept(next.offset_, next.prefix_);
                    else
                        require(next.offset_ == t.size_ && x.source_->offset() == next.offset_,
                                "Unexpected stream offset");
                }
                else
                    x.source_->accept(next.offset_, next.prefix_);
                if (pre_res->ok_ && next.offset_ == cur_end)
                {
                    x.source_->installPrefetched(std::move(std::get<0>(pre_res->data_)),
                                                 std::move(std::get<1>(pre_res->data_)),
                                                 std::move(std::get<2>(pre_res->data_)));
                }
                x.progress("confirmed", next.offset_, next.offset_);
                current = std::move(next);
                retries = 0;
            }
            catch (const UploadError& e)
            {
                // Only discard a fresh request after an unambiguous refusal of Begin.
                // A lost reply must retain its request ID for idempotent replay.
                if (!fresh || !t.id_.empty() || retries ||
                    (e.issue_ != Issue::exists && e.issue_ != Issue::invalid &&
                     e.issue_ != Issue::limit && e.issue_ != Issue::denied))
                    throw;
                rejected = std::current_exception();
            }
            catch (const Retryable&)
            {
                x.check();
                if (++retries > 3)
                    throw;
                current.reset();
                sleep_ms = 500U << (retries - 1);
            }
            if (rejected)
            {
                co_await work::run(x.workers_, work::WorkKind::file, erase);
                std::rethrow_exception(rejected);
            }
            if (sleep_ms)
                co_await delay(sleep_ms);
        }
    }
} // namespace netdisk::service::transfer
