#include "netdisk-cpp/service/grpc/UploadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadStream.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTask.hpp"
#include "netdisk-cpp/service/grpc/ArchiveConflict.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <span>
#include <type_traits>

#include <agrpc/client_callback.hpp>
#include <agrpc/reactor_ptr.hpp>

#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace tx = netdisk::service::transfer;
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        namespace asio = boost::asio;
        using Stub = pb::Transfer::Stub;
        using tx::Operation;
        using tx::Reply;
        using tx::Transfer;

        void checkStatus(const ::grpc::Status& status)
        {
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case OK:
                return;
            case UNAUTHENTICATED:
                throw std::runtime_error("Login expired; sign in again");
            case INVALID_ARGUMENT:
                throw tx::UploadError(tx::Issue::invalid, "Invalid upload parameters");
            case PERMISSION_DENIED:
                throw tx::UploadError(tx::Issue::denied, "Upload denied");
            case RESOURCE_EXHAUSTED:
                throw tx::UploadError(tx::Issue::limit, "Upload limit exceeded");
            case ALREADY_EXISTS:
                throw tx::UploadError(tx::Issue::exists, "File already exists");
            case UNAVAILABLE:
            case DEADLINE_EXCEEDED:
            case ABORTED:
                throw tx::Retryable("Retryable gRPC failure");
            default:
                throw std::runtime_error("Upload gRPC error " +
                                         std::to_string(static_cast<int>(status.error_code())));
            }
        }
        void stats(const pb::FileDeltaStats& in, Reply& r)
        {
            if (in.version() != 1)
                throw std::runtime_error("Invalid delta version");
            r.delta_ = {true,
                        in.fallback(),
                        in.reused_bytes(),
                        in.literal_bytes(),
                        in.signature_bytes(),
                        {},
                        in.source_sha256()};
        }
        auto receipt(const pb::UploadReceipt& response) -> Reply
        {
            Reply r;
            r.id_ = response.upload_id();
            if (response.has_delta())
                stats(response.delta(), r);
            r.size_ = r.offset_ = response.bytes_written();
            r.committed_ = response.committed_at_ms();
            r.digest_ = response.sha256();
            r.state_ = "COMMITTED";
            return r;
        }
        auto describe(const pb::UploadStatus& response) -> Reply
        {
            Reply r;
            r.id_ = response.upload_id();
            if (response.has_delta())
                stats(response.delta(), r);
            r.state_ = response.state();
            r.name_ = response.file_name();
            r.directory_ = response.directory();
            r.size_ = response.file_size();
            r.offset_ = response.committed_offset();
            r.verified_ = response.verified_bytes();
            r.prefix_ = response.prefix_sha256();
            if (response.has_receipt())
            {
                auto original = receipt(response.receipt());
                if (original.id_ != r.id_ || original.size_ != r.size_)
                    throw std::runtime_error("Wrong receipt");
                r.digest_ = std::move(original.digest_);
                r.committed_ = original.committed_;
            }
            return r;
        }
        void setFile(const tx::LocalUpload& t, pb::UploadHeader& header)
        {
            header.set_directory(t.directory_);
            header.set_file_name(t.name_);
            header.set_file_size(t.size_);
            header.set_confirmed(t.confirmed_);
        }

        void observeStatus(tx::TaskSession* task, const ::grpc::Status& status)
        {
            if (!task || status.ok())
                return;
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case INTERNAL:
            {
                constexpr std::string_view prefix = "Partial archive publication: ";
                const auto message = status.error_message();
                if (!task->sending_end_ || !message.starts_with(prefix))
                    return;
                std::uint64_t count{};
                auto end = message.data() + message.size();
                const auto [ptr, ec] = std::from_chars(message.data() + prefix.size(), end, count);
                if (ec == std::errc{} && ptr == end && count <= task->completed_.load())
                    task->published_ = count;
                return;
            }
            case UNAUTHENTICATED:
            case PERMISSION_DENIED:
            case ALREADY_EXISTS:
            case INVALID_ARGUMENT:
            case NOT_FOUND:
            case FAILED_PRECONDITION:
            case DATA_LOSS:
            case RESOURCE_EXHAUSTED:
            case UNIMPLEMENTED:
            case ABORTED:
                task->rejected_ = true;
                break;
            default:
                break;
            }
        }

        class Client
        {
                std::unique_ptr<Stub> stub_;
                std::string token_;
                std::stop_token stop_;
                std::size_t upload_chunk_{tx::chunk_bytes};
                static constexpr std::size_t kStreamChunkCap = 1024U * 1024U;
                static constexpr std::size_t kStreamSlots = 8;
                struct PooledPart
                {
                        std::array<std::string, kStreamSlots> slots_;
                        std::array<std::size_t, kStreamSlots> lens_{};
                        std::size_t count_{};
                        utils::Sha256 hash_;
                        std::string digest_;
                        std::uint64_t off_{};
                        std::uint64_t total_{};
                        bool ok_{};
                };
                std::array<std::shared_ptr<PooledPart>, 2> stream_pool_;
                void authenticate(::grpc::ClientContext& ctx) const
                {
                    ctx.AddMetadata("authorization", "Bearer " + token_);
                }
                template <class In, class Out>
                auto unary(void (Stub::async::*method)(::grpc::ClientContext*, const In*, Out*,
                                                       ::grpc::ClientUnaryReactor*),
                           const In& input, Out& output, tx::TaskSession* task = nullptr)
                    -> cobalt::task<void>
                {
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
                    authenticate(op->context());
                    // A signature page shares the server's outgoing data budget.
                    if constexpr (!std::is_same_v<Out, pb::FileSignatures>)
                        op->context().set_deadline(std::chrono::system_clock::now() +
                                                   std::chrono::seconds(60));
                    op->start(method, stub_->async(), input, output);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    observeStatus(task, status);
                    checkStatus(status);
                }

                auto streamBidi(Transfer& x, pb::UploadStatus& last_out) -> cobalt::task<void>
                {
                    const auto conn_ex = co_await cobalt::this_coro::executor;
                    auto ex = conn_ex;
                    auto op = agrpc::make_reactor<
                        agrpc::ClientBidiReactor<pb::WriteUploadRequest, pb::UploadStatus>>(ex);
                    authenticate(op->context());
                    const auto& task = x.task_;
                    const auto start_off = x.source_->offset();
                    op->start(&Stub::async::StreamUpload, stub_->async());
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    if (!x.options_.flow_.limited())
                    {
                        for (auto& slot : stream_pool_)
                            if (!slot)
                                slot = std::make_shared<PooledPart>();
                        struct Pending
                        {
                                std::uint64_t end_{};
                                utils::Sha256 hash_;
                                std::string digest_;
                        };
                        std::deque<Pending> inflight;
                        std::exception_ptr rd_err;
                        bool rd_done = false;
                        asio::steady_timer wake(ex);
                        wake.expires_at(asio::steady_timer::time_point::max());
                        auto reader = [&](asio::executor_arg_t,
                                          cobalt::executor) -> cobalt::promise<void>
                        {
                            try
                            {
                                pb::UploadStatus ack;
                                while (true)
                                {
                                    ack.Clear();
                                    op->initiate_read(ack);
                                    if (!co_await op->wait_for_read(cobalt::use_op))
                                        break;
                                    if (inflight.empty() ||
                                        ack.committed_offset() != inflight.front().end_ ||
                                        ack.prefix_sha256() != inflight.front().digest_)
                                        throw std::runtime_error("Bad stream ACK");
                                    auto item = std::move(inflight.front());
                                    inflight.pop_front();
                                    x.source_->acceptStream(item.end_, std::move(item.hash_),
                                                            item.digest_);
                                    x.progress("confirmed", item.end_, item.end_);
                                    last_out = ack;
                                    wake.cancel();
                                }
                            }
                            catch (...)
                            {
                                rd_err = std::current_exception();
                                wake.cancel();
                            }
                            rd_done = true;
                        };
                        auto rd = reader(asio::executor_arg, conn_ex);
                        auto fill_part = [](PooledPart& part, tx::UploadSource* source,
                                            std::uint64_t off, utils::Sha256 base)
                        {
                            std::array<std::span<char>, kStreamSlots> spans{};
                            for (std::size_t i = 0; i < kStreamSlots; ++i)
                            {
                                part.slots_[i].resize(kStreamChunkCap);
                                spans[i] = part.slots_[i];
                            }
                            auto [total, hd] = source->readInto(off, spans, std::move(base), true);
                            part.off_ = off;
                            part.total_ = total;
                            part.hash_ = std::move(hd.first);
                            part.digest_ = std::move(hd.second);
                            part.count_ = 0;
                            std::uint64_t rem = total;
                            for (std::size_t i = 0; i < kStreamSlots && rem; ++i)
                            {
                                const auto take = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(rem, kStreamChunkCap));
                                part.lens_[i] = take;
                                rem -= take;
                                ++part.count_;
                            }
                            part.ok_ = true;
                        };
                        int cur_idx = 0;
                        {
                            auto& p0 = *stream_pool_[cur_idx];
                            const auto first_data = x.source_->data();
                            p0.off_ = start_off;
                            p0.total_ = first_data.size();
                            p0.hash_ = x.source_->cloneCandidate();
                            p0.digest_ = x.source_->part();
                            p0.count_ = 0;
                            std::size_t pos = 0;
                            for (std::size_t i = 0; i < kStreamSlots && pos < first_data.size();
                                 ++i)
                            {
                                const auto take =
                                    std::min(kStreamChunkCap, first_data.size() - pos);
                                p0.slots_[i].resize(take);
                                std::memcpy(p0.slots_[i].data(), first_data.data() + pos, take);
                                p0.lens_[i] = take;
                                pos += take;
                                ++p0.count_;
                            }
                            (void)x.source_->takeBlock();
                            p0.ok_ = true;
                        }
                        std::optional<cobalt::promise<void>> pf_task;
                        std::exception_ptr wr_err;
                        try
                        {
                            pb::WriteUploadRequest msg;
                            auto send = [&]() -> cobalt::task<bool>
                            {
                                op->initiate_write(msg);
                                co_return co_await op->wait_for_write(cobalt::use_op);
                            };
                            msg.mutable_header()->set_upload_id(task.id_);
                            msg.mutable_header()->set_offset(start_off);
                            msg.mutable_header()->set_prefix_digest(true);
                            if (!co_await send())
                                throw tx::Retryable("gRPC bidi header failed");
                            while (true)
                            {
                                while (inflight.size() >= tx::StreamWindow::max_inflight &&
                                       !rd_err && !rd_done)
                                {
                                    wake.expires_at(asio::steady_timer::time_point::max());
                                    boost::system::error_code ec;
                                    co_await wake.async_wait(
                                        asio::redirect_error(cobalt::use_op, ec));
                                }
                                if (rd_err)
                                    std::rethrow_exception(rd_err);
                                auto& cur = *stream_pool_[cur_idx];
                                const auto next_off = cur.off_ + cur.total_;
                                inflight.push_back(
                                    Pending{next_off, std::move(cur.hash_), cur.digest_});
                                const bool has_next = next_off < task.size_;
                                const bool can_pf =
                                    has_next &&
                                    (task.size_ - next_off) >= tx::StreamWindow::short_tail_bytes;
                                const int next_idx = 1 - cur_idx;
                                auto next_part = stream_pool_[next_idx];
                                next_part->ok_ = false;
                                if (can_pf)
                                {
                                    auto base_clone = inflight.back().hash_.clone();
                                    auto* source = x.source_.get();
                                    auto* workers = &x.workers_;
                                    auto stop = stop_;
                                    auto launch =
                                        [workers, source, next_off, next_part,
                                         base = std::move(base_clone), stop, fill_part](
                                            asio::executor_arg_t,
                                            cobalt::executor) mutable -> cobalt::promise<void>
                                    {
                                        auto job = [source, next_off, next_part,
                                                    b = std::move(base), fill_part]() mutable
                                        { fill_part(*next_part, source, next_off, std::move(b)); };
                                        try
                                        {
                                            co_await core::work::run(*workers,
                                                                     core::work::WorkKind::file,
                                                                     std::move(job), stop);
                                        }
                                        catch (...)
                                        {
                                        }
                                    };
                                    pf_task.emplace(launch(asio::executor_arg, conn_ex));
                                }
                                std::uint64_t off_in_part = 0;
                                for (std::size_t i = 0; i < cur.count_; ++i)
                                {
                                    x.check();
                                    auto* chunk = msg.mutable_chunk();
                                    cur.slots_[i].resize(cur.lens_[i]);
                                    chunk->set_offset(cur.off_ + off_in_part);
                                    chunk->mutable_data()->swap(cur.slots_[i]);
                                    const bool ok = co_await send();
                                    chunk->mutable_data()->swap(cur.slots_[i]);
                                    if (!ok)
                                        throw tx::Retryable("gRPC bidi chunk failed");
                                    off_in_part += cur.lens_[i];
                                }
                                auto* dg = msg.mutable_part_digest();
                                dg->set_offset(cur.off_);
                                dg->set_length(cur.total_);
                                dg->set_sha256(cur.digest_);
                                dg->set_prefix(true);
                                if (!co_await send())
                                    throw tx::Retryable("gRPC bidi digest failed");
                                if (pf_task)
                                {
                                    co_await *pf_task;
                                    pf_task.reset();
                                }
                                if (!has_next)
                                    break;
                                if (!can_pf)
                                {
                                    auto base_clone = inflight.back().hash_.clone();
                                    auto* source = x.source_.get();
                                    auto job = [source, next_off, next_part,
                                                b = std::move(base_clone), fill_part]() mutable
                                    { fill_part(*next_part, source, next_off, std::move(b)); };
                                    co_await core::work::run(x.workers_, core::work::WorkKind::file,
                                                             std::move(job), stop_);
                                }
                                if (!next_part->ok_)
                                    throw std::runtime_error("Prefetch failed");
                                cur_idx = next_idx;
                            }
                            op->initiate_writes_done();
                            if (!co_await op->wait_for_writes_done(cobalt::use_op))
                                throw tx::Retryable("gRPC bidi writes_done failed");
                        }
                        catch (...)
                        {
                            wr_err = std::current_exception();
                            op->context().TryCancel();
                        }
                        if (pf_task)
                        {
                            co_await *pf_task;
                            pf_task.reset();
                        }
                        co_await rd;
                        auto status = co_await op->wait_for_finish(cobalt::use_op);
                        if (wr_err)
                            std::rethrow_exception(wr_err);
                        if (rd_err)
                            std::rethrow_exception(rd_err);
                        checkStatus(status);
                        if (!inflight.empty())
                            throw tx::Retryable("Incomplete gRPC stream ACKs");
                        co_return;
                    }
                    tx::StreamWindow win(x);
                    std::exception_ptr rd_err;
                    bool rd_done = false;
                    asio::steady_timer wake(ex);
                    wake.expires_at(asio::steady_timer::time_point::max());
                    auto reader = [&](asio::executor_arg_t,
                                      cobalt::executor) -> cobalt::promise<void>
                    {
                        try
                        {
                            pb::UploadStatus ack;
                            while (true)
                            {
                                ack.Clear();
                                op->initiate_read(ack);
                                if (!co_await op->wait_for_read(cobalt::use_op))
                                    break;
                                win.acceptAck(ack.committed_offset(), ack.prefix_sha256());
                                last_out = ack;
                                wake.cancel();
                            }
                        }
                        catch (...)
                        {
                            rd_err = std::current_exception();
                            wake.cancel();
                        }
                        rd_done = true;
                    };
                    auto rd = reader(asio::executor_arg, conn_ex);
                    std::exception_ptr wr_err;
                    try
                    {
                        pb::WriteUploadRequest msg;
                        auto send = [&]() -> cobalt::task<bool>
                        {
                            op->initiate_write(msg);
                            co_return co_await op->wait_for_write(cobalt::use_op);
                        };
                        msg.mutable_header()->set_upload_id(task.id_);
                        msg.mutable_header()->set_offset(start_off);
                        msg.mutable_header()->set_prefix_digest(true);
                        if (!co_await send())
                            throw tx::Retryable("gRPC bidi header failed");
                        do
                        {
                            while (win.inflight() >= tx::StreamWindow::max_inflight && !rd_err &&
                                   !rd_done)
                            {
                                wake.expires_at(asio::steady_timer::time_point::max());
                                boost::system::error_code ec;
                                co_await wake.async_wait(asio::redirect_error(cobalt::use_op, ec));
                            }
                            if (rd_err)
                                std::rethrow_exception(rd_err);
                            const auto cur_off = win.curOffset();
                            const auto cur_data = win.curData();
                            const auto& cur_dig = win.curDigest();
                            win.pushCurrent();
                            win.beginPrefetch(conn_ex, stop_);
                            std::size_t sent = 0;
                            while (sent < cur_data.size())
                            {
                                x.check();
                                std::size_t capacity =
                                    std::min<std::size_t>(x.stream_chunk_, cur_data.size() - sent);
                                std::optional<tx::RateGrant> grant;
                                if (x.options_.flow_.limited())
                                {
                                    grant.emplace(co_await x.options_.flow_.acquire(
                                        capacity, x.options_.stop_));
                                    capacity = grant->size();
                                }
                                if (grant)
                                    grant->commit(capacity);
                                auto* chunk = msg.mutable_chunk();
                                chunk->set_offset(cur_off + sent);
                                chunk->set_data(cur_data.data() + sent, capacity);
                                if (!co_await send())
                                    throw tx::Retryable("gRPC bidi chunk failed");
                                sent += capacity;
                            }
                            auto* dg = msg.mutable_part_digest();
                            dg->set_offset(cur_off);
                            dg->set_length(cur_data.size());
                            dg->set_sha256(cur_dig);
                            dg->set_prefix(true);
                            if (!co_await send())
                                throw tx::Retryable("gRPC bidi digest failed");
                        }
                        while (co_await win.advance(stop_));
                        op->initiate_writes_done();
                        if (!co_await op->wait_for_writes_done(cobalt::use_op))
                            throw tx::Retryable("gRPC bidi writes_done failed");
                    }
                    catch (...)
                    {
                        wr_err = std::current_exception();
                        op->context().TryCancel();
                    }
                    co_await win.waitPrefetch();
                    co_await rd;
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (wr_err)
                        std::rethrow_exception(wr_err);
                    if (rd_err)
                        std::rethrow_exception(rd_err);
                    checkStatus(status);
                    if (!win.empty())
                        throw tx::Retryable("Incomplete gRPC stream ACKs");
                }
                template <class In, class Out>
                auto stream(void (Stub::async::*method)(::grpc::ClientContext*, Out*,
                                                        ::grpc::ClientWriteReactor<In>*),
                            Transfer& x, Out& output) -> cobalt::task<void>
                {
                    constexpr bool plain = std::is_same_v<In, pb::UploadFileRequest>;
                    constexpr bool delta = std::is_same_v<In, pb::WriteUploadDeltaRequest>;
                    auto ex = asio::make_strand(co_await cobalt::this_coro::executor);
                    auto op = agrpc::make_reactor<agrpc::ClientWriteReactor<In>>(ex);
                    authenticate(op->context());
                    const auto& task = x.task_;
                    const auto start = x.source_->offset();
                    const auto length = plain ? task.size_ : x.source_->data().size();
                    In msg;
                    if constexpr (plain)
                        setFile(task, *msg.mutable_header());
                    else
                    {
                        msg.mutable_header()->set_upload_id(task.id_);
                        msg.mutable_header()->set_offset(start);
                        if (x.prefix_digest_)
                            msg.mutable_header()->set_prefix_digest(true);
                        if constexpr (delta)
                        {
                            msg.mutable_header()->set_fallback(!x.cursor_);
                            msg.mutable_header()->set_source_sha256(x.plan_->digest_);
                        }
                    }
                    auto send = [&]() -> cobalt::task<bool>
                    {
                        op->initiate_write(msg);
                        co_return co_await op->wait_for_write(cobalt::use_op);
                    };
                    std::exception_ptr failure;
                    op->start(method, stub_->async(), output);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    bool ok = false;
                    try
                    {
                        ok = co_await send();
                        std::uint64_t sent = 0;
                        if constexpr (delta)
                        {
                            for (auto& s : x.slices_)
                            {
                                if (!ok)
                                    break;
                                x.check();
                                if (x.options_.flow_.limited())
                                    co_await x.options_.flow_.consume(
                                        16 + (s.copy_ ? 0 : s.length_), x.options_.stop_);
                                if (s.copy_)
                                {
                                    auto& op = *msg.mutable_copy();
                                    op.set_output_offset(s.output_offset_);
                                    op.set_basis_offset(s.source_offset_);
                                    op.set_length(s.length_);
                                }
                                else
                                {
                                    auto& part = *msg.mutable_literal();
                                    part.set_offset(s.output_offset_);
                                    part.set_data(x.source_->data().data() + sent, s.length_);
                                }
                                ok = co_await send();
                                if (ok)
                                {
                                    sent += s.length_;
                                    x.progress("sending", start + sent, start);
                                }
                            }
                        }
                        else if constexpr (plain)
                        {
                            if (!x.options_.flow_.limited() && length > 0)
                            {
                                const std::size_t cap = static_cast<std::size_t>(
                                    std::min<std::uint64_t>(upload_chunk_, length));
                                std::array<std::shared_ptr<std::string>, 2> slots{
                                    std::make_shared<std::string>(),
                                    std::make_shared<std::string>()};
                                for (auto& sl : slots)
                                    sl->resize(cap);
                                auto* source = x.source_.get();
                                auto* workers = &x.workers_;
                                auto stop = stop_;
                                auto read_slot = [workers, source,
                                                  stop](std::shared_ptr<std::string> sl,
                                                        std::size_t cap_sz, std::size_t& out_len,
                                                        asio::executor_arg_t,
                                                        cobalt::executor) -> cobalt::promise<bool>
                                {
                                    auto job = [source, sl, cap_sz, &out_len]()
                                    {
                                        sl->resize(cap_sz);
                                        out_len = source->readRaw(*sl);
                                    };
                                    try
                                    {
                                        co_await core::work::run(
                                            *workers, core::work::WorkKind::file, job, stop);
                                        co_return true;
                                    }
                                    catch (...)
                                    {
                                        co_return false;
                                    }
                                };
                                std::array<std::size_t, 2> lens{};
                                int cur = 0;
                                {
                                    auto job = [source, sl = slots[cur], &n = lens[cur]]()
                                    { n = source->readRaw(*sl); };
                                    co_await core::work::run(x.workers_, core::work::WorkKind::file,
                                                             job, stop_);
                                }
                                while (ok && sent < length)
                                {
                                    x.check();
                                    const std::size_t cur_len = lens[cur];
                                    const int next = 1 - cur;
                                    const bool has_next = sent + cur_len < length;
                                    std::optional<cobalt::promise<bool>> pf;
                                    if (has_next)
                                        pf.emplace(read_slot(slots[next], cap, lens[next],
                                                             asio::executor_arg, ex));
                                    auto* chunk = msg.mutable_chunk();
                                    slots[cur]->resize(cur_len);
                                    chunk->set_offset(start + sent);
                                    chunk->mutable_data()->swap(*slots[cur]);
                                    ok = co_await send();
                                    chunk->mutable_data()->swap(*slots[cur]);
                                    if (pf)
                                    {
                                        const bool pf_ok = co_await *pf;
                                        pf.reset();
                                        if (!pf_ok && ok)
                                            throw std::runtime_error("Prefetch read failed");
                                    }
                                    if (ok)
                                    {
                                        sent += cur_len;
                                        x.progress("sending", start + sent, start);
                                    }
                                    cur = next;
                                }
                            }
                            else
                                while (ok && sent < length)
                                {
                                    x.check();
                                    std::size_t capacity = upload_chunk_;
                                    std::optional<tx::RateGrant> grant;
                                    if (x.options_.flow_.limited())
                                    {
                                        grant.emplace(co_await x.options_.flow_.acquire(
                                            std::min<std::uint64_t>(length - sent, capacity),
                                            x.options_.stop_));
                                        capacity = grant->size();
                                    }
                                    auto bytes = co_await x.read(capacity);
                                    if (grant)
                                        grant->commit(bytes.size());
                                    auto* chunk = msg.mutable_chunk();
                                    chunk->set_offset(start + sent);
                                    chunk->set_data(bytes.data(), bytes.size());
                                    ok = co_await send();
                                    if (ok)
                                    {
                                        sent += bytes.size();
                                        x.progress("sending", start + sent, start);
                                    }
                                }
                        }
                        else
                            while (ok && sent < length)
                            {
                                x.check();
                                std::string_view bytes;
                                auto capacity = x.chunk_;
                                std::optional<tx::RateGrant> grant;
                                if (x.options_.flow_.limited())
                                {
                                    grant.emplace(co_await x.options_.flow_.acquire(
                                        std::min<std::uint64_t>(length - sent, capacity),
                                        x.options_.stop_));
                                    capacity = grant->size();
                                }
                                if constexpr (plain)
                                    bytes = co_await x.read(capacity);
                                else
                                    bytes = x.source_->data().substr(static_cast<std::size_t>(sent),
                                                                     capacity);
                                if (grant)
                                    grant->commit(bytes.size());
                                auto* chunk = msg.mutable_chunk();
                                chunk->set_offset(start + sent);
                                chunk->set_data(bytes.data(), bytes.size());
                                ok = co_await send();
                                if (ok)
                                {
                                    sent += bytes.size();
                                    x.progress("sending", start + sent, start);
                                }
                            }
                        if (ok)
                        {
                            x.check();
                            if constexpr (plain)
                                msg.mutable_commit();
                            else
                            {
                                auto* digest = msg.mutable_part_digest();
                                digest->set_offset(start);
                                digest->set_length(length);
                                digest->set_sha256(x.source_->part());
                                if (x.prefix_digest_)
                                    digest->set_prefix(true);
                            }
                            ok = co_await send();
                        }
                        if (ok)
                        {
                            op->initiate_writes_done();
                            ok = co_await op->wait_for_writes_done(cobalt::use_op);
                        }
                    }
                    catch (...)
                    {
                        failure = std::current_exception();
                        op->context().TryCancel();
                    }
                    auto status = co_await op->wait_for_finish(cobalt::use_op);
                    if (failure)
                        std::rethrow_exception(failure);
                    checkStatus(status);
                    if (!ok)
                        throw tx::Retryable("gRPC write interrupted");
                }

            public:
                Client(const client::ClientOptions& options, const std::string& token,
                       bool direct = false)
                    : token_(token), stop_(options.stop_)
                {
                    if (!options.grpc_port_)
                        throw std::invalid_argument("Missing --grpc-port");
                    stub_ = pb::Transfer::NewStub(createChannel(options, direct));
                }
                auto lookup(const std::string& id) -> cobalt::task<tx::ArchiveStatus>
                {
                    pb::ArchiveReceiptRequest request;
                    request.set_receipt_id(id);
                    pb::ArchiveReceiptStatus response;
                    co_await unary(&Stub::async::GetArchiveUploadReceipt, request, response);
                    tx::ArchiveStatus out;
                    out.id_ = response.receipt_id();
                    out.created_ = response.created_at_ms();
                    out.finished_ = response.finished_at_ms();
                    out.published_ = response.published_files();
                    switch (response.state())
                    {
                    case pb::ARCHIVE_RECEIVING:
                        out.state_ = tx::ReceiptState::receiving;
                        break;
                    case pb::ARCHIVE_PUBLISHING:
                        out.state_ = tx::ReceiptState::publishing;
                        break;
                    case pb::ARCHIVE_COMMITTED:
                        out.state_ = tx::ReceiptState::committed;
                        break;
                    case pb::ARCHIVE_PARTIAL:
                        out.state_ = tx::ReceiptState::partial;
                        break;
                    case pb::ARCHIVE_IN_DOUBT:
                        out.state_ = tx::ReceiptState::in_doubt;
                        break;
                    case pb::ARCHIVE_FAILED:
                        out.state_ = tx::ReceiptState::failed;
                        break;
                    default:
                        throw std::runtime_error("Unknown archive receipt state");
                    }
                    auto error = tx::receiptError(out.state_);
                    if (out.state_ == tx::ReceiptState::failed &&
                        utils::compression::comparisonError(response.error_code()))
                    {
                        out.failure_ = response.error_code();
                        error = out.failure_;
                    }
                    if (response.has_error_code() != !error.empty() ||
                        response.error_code() != error ||
                        response.has_published_files() !=
                            (out.state_ == tx::ReceiptState::partial) ||
                        response.has_finished_at_ms() != (out.finished_ > 0))
                        throw std::runtime_error("Invalid archive receipt fields");
                    if (response.has_receipt())
                    {
                        const auto& r = response.receipt();
                        if (r.receipt_id() != id)
                            throw std::runtime_error("Unexpected archive receipt");
                        out.receipt_ = tx::ArchiveReceipt{
                            r.archive_size(),
                            r.extracted_size(),
                            r.file_count(),
                            r.directory_count(),
                            r.sha256(),
                            linkwire::stats(r),
                            skipwire::stats(r),
                            false,
                            {},
                            r.has_incremental() ? std::optional(decodeIncremental(r.incremental()))
                                                : std::nullopt};
                    }
                    tx::validateStatus(out, id);
                    co_return out;
                }
                auto send(tx::ArchiveUploadTransfer& x) -> cobalt::task<tx::ArchiveReceipt>
                {
                    pb::GetCapabilitiesRequest query;
                    pb::GetCapabilitiesResponse caps;
                    co_await unary(&Stub::async::GetCapabilities, query, caps, x.task_.get());
                    const auto& profile = *x.plan_.profile_;
                    bool match = false;
                    for (const auto& p : caps.download())
                    {
                        if (p.method() == profile.method_ && p.codec() == profile.codec_ &&
                            p.min_level() <= x.plan_.level_ && p.max_level() >= x.plan_.level_)
                            match = true;
                    }
                    if (caps.version() != 1 || !caps.upload_archive() || !match ||
                        (x.request_.conflict_ == skipwire::Policy::skip_identical &&
                         (caps.archive_conflicts().version() != 1 ||
                          !caps.archive_conflicts().skip_identical())) ||
                        (x.request_.conflict_ == skipwire::Policy::overwrite_if_different &&
                         (caps.archive_conflicts().version() != 1 ||
                          !caps.archive_conflicts().overwrite_if_different())) ||
                        (x.request_.conflict_ == utils::compression::ArchiveConflictPolicy::skip &&
                         (caps.archive_conflicts().version() != 1 ||
                          !caps.archive_conflicts().skip_existing())) ||
                        (x.plan_.links_ &&
                         !linkwire::supports(caps.archive_links(), true, profile.method_,
                                             x.request_.links_ == linkwire::Mode::copy)))
                    {
                        if (x.task_)
                            x.task_->rejected_ = true;
                        throw std::runtime_error(
                            "Unsupported archive upload or compression profile");
                    }
                    const auto executor = co_await cobalt::this_coro::executor;
                    auto op =
                        agrpc::make_reactor<agrpc::ClientWriteReactor<pb::UploadArchiveRequest>>(
                            asio::make_strand(executor));
                    authenticate(op->context());
                    pb::UploadArchiveRequest message;
                    pb::UploadArchiveResponse response;
                    auto* header = message.mutable_header();
                    if (x.request_.plan_)
                        encodeTicket(x.request_.plan_->key_, *header->mutable_incremental());
                    else if (skipsExisting(x.request_.conflict_))
                        skipwire::setDirectory(*header, x.request_.conflict_,
                                               x.request_.directory_);
                    else if (x.plan_.links_)
                    {
                        auto* linked = header->mutable_linked();
                        linked->set_directory(x.request_.directory_);
                        linkwire::encode(x.request_.links_, *linked->mutable_options());
                    }
                    else
                        header->set_directory(x.request_.directory_);
                    header->set_method(std::string(profile.method_));
                    header->set_codec(std::string(profile.codec_));
                    header->set_level(x.plan_.level_);
                    header->set_confirmed(x.request_.conflict_ ==
                                          utils::compression::ArchiveConflictPolicy::overwrite);
                    if (caps.archive_receipts().retention_seconds())
                    {
                        x.enableReceipts(lookupArchive);
                        header->set_receipt_id(x.check_->id_);
                    }
                    bool committing = false;
                    auto write = [&]() -> cobalt::task<bool>
                    {
                        op->initiate_write(message);
                        co_return co_await op->wait_for_write(cobalt::use_op);
                    };
                    op->start(&Stub::async::UploadArchive, stub_->async(), response);
                    std::stop_callback cancel(stop_, [&] { op->context().TryCancel(); });
                    bool ok = false;
                    std::exception_ptr failure;
                    try
                    {
                        ok = co_await write();
                        if (ok)
                            x.start(executor, x.plan_.blockSize());
                        while (ok)
                        {
                            auto* chunk = message.mutable_chunk();
                            chunk->set_offset(x.sent());
                            auto& data = *chunk->mutable_data();
                            data.resize(tx::chunk_bytes);
                            auto count = co_await x.read(std::span(data));
                            if (!count)
                                break;
                            data.resize(count);
                            ok = co_await write();
                            if (ok)
                                x.advance(count);
                        }
                        if (ok)
                        {
                            auto* commit = message.mutable_commit();
                            commit->set_archive_size(x.sent());
                            commit->set_sha256(x.digest());
                            co_await x.prepareCommit();
                            if (stop_.stop_requested())
                                throw std::runtime_error("Archive stopped");
                            committing = true;
                            if (x.task_)
                            {
                                x.task_->count_ = x.task_->completed_.load();
                                x.task_->sending_end_ = true;
                            }
                            ok = co_await write();
                        }
                        if (ok)
                        {
                            op->initiate_writes_done();
                            ok = co_await op->wait_for_writes_done(cobalt::use_op);
                        }
                    }
                    catch (...)
                    {
                        failure = std::current_exception();
                        op->context().TryCancel();
                    }
                    if (!ok)
                        x.cancel();
                    const auto status = co_await op->wait_for_finish(cobalt::use_op);
                    observeStatus(x.task_.get(), status);
                    if (utils::compression::comparisonError(status.error_message()))
                        throw std::runtime_error(status.error_message());
                    using enum ::grpc::StatusCode;
                    if ((status.error_code() == UNAVAILABLE ||
                         status.error_code() == DEADLINE_EXCEEDED ||
                         status.error_code() == CANCELLED || status.error_code() == UNKNOWN))
                        if (auto restored = co_await x.recover(token_, committing))
                            co_return *restored;
                    if (failure)
                        std::rethrow_exception(failure);
                    if (!status.ok() &&
                        status.error_message().starts_with("Partial archive publication: "))
                        throw std::runtime_error(status.error_message());
                    checkStatus(status);
                    if (!ok || (x.check_ && response.receipt_id() != x.check_->id_))
                        throw std::runtime_error("Archive upload not confirmed");
                    co_return tx::ArchiveReceipt{
                        response.archive_size(),
                        response.extracted_size(),
                        response.file_count(),
                        response.directory_count(),
                        response.sha256(),
                        linkwire::stats(response),
                        skipwire::stats(response),
                        false,
                        {},
                        response.has_incremental()
                            ? std::optional(decodeIncremental(response.incremental()))
                            : std::nullopt};
                }
                auto exchange(Operation op, Transfer& x) -> cobalt::task<Reply>
                {
                    x.check();
                    const auto& t = x.task_;
                    if (op == Operation::capabilities)
                    {
                        pb::GetCapabilitiesRequest input;
                        pb::GetCapabilitiesResponse caps;
                        co_await unary(&Stub::async::GetCapabilities, input, caps);
                        if (caps.version() != 1)
                            throw std::runtime_error("Unsupported gRPC version");
                        Reply r;
                        r.ordinary_ = caps.upload_file();
                        upload_chunk_ = caps.upload_chunk_bytes()
                                            ? std::min<std::size_t>(tx::stream_chunk_bytes,
                                                                    caps.upload_chunk_bytes())
                                            : tx::chunk_bytes;
                        const auto& d = caps.file_delta();
                        r.supports_delta_ = d.version() == 1 && d.upload() &&
                                            d.weak_algorithm() == "rollsum32" &&
                                            d.strong_algorithm() == "sha256";
                        if (caps.has_resumable_upload())
                        {
                            auto& c = caps.resumable_upload();
                            if (!c.max_chunk_bytes() || !c.checkpoint_bytes() ||
                                c.checkpoint_bytes() > std::numeric_limits<unsigned>::max())
                                throw std::runtime_error("Invalid gRPC capabilities");
                            r.checkpoint_ = static_cast<unsigned>(c.checkpoint_bytes());
                            r.chunk_ = c.max_chunk_bytes();
                            r.cross_ = c.cross_protocol();
                            r.prefix_digest_ = c.prefix_digest();
                            r.stream_upload_ = c.stream_upload();
                            r.stream_chunk_ = c.stream_chunk_bytes();
                        }
                        co_return r;
                    }
                    if (op == Operation::ordinary)
                    {
                        pb::UploadFileResponse response;
                        co_await stream(&Stub::async::UploadFile, x, response);
                        Reply r;
                        r.state_ = "UPLOADED";
                        r.size_ = r.offset_ = response.bytes_written();
                        co_return r;
                    }
                    if (op == Operation::commit)
                    {
                        pb::CommitUploadRequest input;
                        input.set_upload_id(t.id_);
                        input.set_sha256(t.digest_);
                        pb::UploadReceipt out;
                        co_await unary(&Stub::async::CommitUpload, input, out);
                        co_return receipt(out);
                    }
                    if (op == Operation::signatures)
                    {
                        pb::FileSignatureRequest input;
                        input.set_upload_id(t.id_);
                        input.set_first_block(x.first_block_);
                        pb::FileSignatures page;
                        co_await unary(&Stub::async::GetUploadSignatures, input, page);
                        if (page.first_block() != x.first_block_)
                            throw std::runtime_error("Invalid signature page");
                        Reply r;
                        r.size_ = page.basis_size();
                        r.signatures_ = std::move(*page.mutable_signatures());
                        co_return r;
                    }
                    pb::UploadStatus out;
                    if (op == Operation::begin)
                    {
                        pb::BeginUploadRequest input;
                        input.set_request_id(tx::binary(t.task_, 16));
                        input.set_digest_mode(pb::STREAMING);
                        input.set_delta(t.delta_);
                        setFile(t, *input.mutable_file());
                        co_await unary(&Stub::async::BeginUpload, input, out);
                    }
                    else if (op == Operation::write)
                    {
                        if (t.delta_)
                            co_await stream(&Stub::async::WriteUploadDelta, x, out);
                        else if (x.prefix_digest_ && x.stream_upload_)
                            co_await streamBidi(x, out);
                        else
                            co_await stream(&Stub::async::WriteUpload, x, out);
                    }
                    else
                    {
                        pb::UploadReference input;
                        input.set_upload_id(t.id_);
                        if (op == Operation::status)
                            co_await unary(&Stub::async::GetUploadStatus, input, out);
                        else
                            co_await unary(&Stub::async::AbortUpload, input, out);
                    }
                    co_return describe(out);
                }
        };
    } // namespace
    auto lookupArchive(const client::ClientOptions& options, const std::string& token,
                       const std::string& id) -> cobalt::task<tx::ArchiveStatus>
    {
        Client peer(options, token, true);
        co_return co_await peer.lookup(id);
    }
    auto sendTaskArchive(const client::ClientOptions& options,
                         const client::ArchiveUploadRequest& request, const std::string& token,
                         const core::work::WorkPermit& permit,
                         std::shared_ptr<tx::TaskSession> task) -> cobalt::task<void>
    {
        Client peer(options, token, true);
        co_await tx::executeArchiveUpload(options, request, permit,
                                          pro::make_proxy_view<tx::ArchiveUploadTransport>(peer),
                                          std::move(task));
    }
    struct UploadSession : Client
    {
            using Client::Client;
    };

    auto uploadArchive(const client::ClientOptions& options, core::work::WorkManager& workers,
                       const client::ArchiveUploadRequest& request, const std::string& token,
                       std::shared_ptr<UploadSession>& session)
        -> cobalt::task<client::ArchiveUploadResult>
    {
        if (!session)
            session = std::make_shared<UploadSession>(options, token);
        co_return co_await tx::runArchiveUpload(
            options, workers, request, pro::make_proxy_view<tx::ArchiveUploadTransport>(*session));
    }
    auto upload(Transfer& transfer, const client::Request& request, const std::string& token,
                std::shared_ptr<UploadSession>& session) -> cobalt::task<client::Result>
    {
        if (!session)
            session = std::make_shared<UploadSession>(transfer.options_, token);
        auto& peer = *session;
        co_return co_await tx::runUpload(pro::make_proxy_view<tx::UploadTransport>(peer), transfer,
                                         request);
    }
} // namespace netdisk::service::grpc
