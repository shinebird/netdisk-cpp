#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/delta/DeltaCursor.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <exception>
#include <mutex>
#include <utility>
#include <vector>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::transfer
{
    namespace asio = boost::asio;
    namespace work = core::work;
    namespace cobalt = boost::cobalt;

    void DownloadTransfer::progress(const char* phase) const
    {
        if (!options_.progress_)
            return;
        const auto& r = sink_.record();
        const auto persistent = options_.mode_ != client::ResumeMode::off && !r.version_.empty();
        client::Progress p{phase,
                           persistent ? r.task_ : std::string{},
                           r.remote_.substr(r.remote_.find_last_of("/\\") + 1),
                           sink_.received(),
                           r.confirmed_,
                           r.size_};
        p.delta_ = r.delta_;
        options_.progress_(p);
    }

    auto DownloadTransfer::begin(std::uint64_t size, std::uint64_t first, std::uint64_t length,
                                 const std::string& version) -> cobalt::task<void>
    {
        if (!version.empty() &&
            (version.size() != 64 ||
             version.find_first_not_of("0123456789abcdef") != std::string::npos))
            throw std::runtime_error("Invalid remote file version");
        if (range_end_)
        {
            const auto& r = sink_.record();
            if (header_ || first != range_start_ || first != sink_.received() || size != r.size_ ||
                length != range_end_ - first || version != r.version_)
                throw std::runtime_error("Invalid delta range");
            header_ = true;
            co_return;
        }
        if (header_ || first != sink_.received() || first > size || length != size - first)
            throw std::runtime_error("Invalid download header");
        auto start = [&] { sink_.begin(size, version); };
        co_await work::run(workers_, work::WorkKind::file, start, options_.stop_);
        header_ = true;
        progress("receiving");
    }
    auto DownloadTransfer::write(std::uint64_t offset, std::string_view bytes) -> cobalt::task<void>
    {
        if (!header_ || (range_end_ && (offset > range_end_ || bytes.size() > range_end_ - offset)))
            throw std::runtime_error("Missing download header");
        if (options_.flow_.limited())
            co_await options_.flow_.consume(bytes.size(), options_.stop_);
        auto append = [&] { sink_.append(offset, bytes); };
        co_await work::run(workers_, work::WorkKind::file, append, options_.stop_);
        progress("receiving");
    }

    struct DownloadPipe::State
    {
            static constexpr std::size_t max_bytes = 4U * 1024U * 1024U;
            std::size_t max_chunk_{chunk_bytes};
            std::mutex mutex_;
            std::deque<std::pair<std::uint64_t, std::string>> queue_;
            std::vector<std::string> pool_;
            std::size_t queued_bytes_{};
            std::size_t pool_bytes_{};
            std::exception_ptr error_;
    };

    DownloadPipe::DownloadPipe(DownloadTransfer& transfer, std::size_t max_chunk)
        : transfer_(transfer), state_(std::make_shared<State>())
    {
        if (max_chunk)
            state_->max_chunk_ = max_chunk;
    }
    DownloadPipe::~DownloadPipe() = default;

    auto DownloadPipe::takeBuffer(std::size_t capacity) -> std::string
    {
        std::string buffer;
        {
            std::lock_guard lock(state_->mutex_);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
            if (!state_->pool_.empty())
            {
                buffer = std::move(state_->pool_.back());
                state_->pool_bytes_ -= buffer.capacity();
                state_->pool_.pop_back();
            }
        }
        buffer.resize(capacity);
        return buffer;
    }

    auto DownloadPipe::drain(asio::executor_arg_t, cobalt::executor) -> cobalt::promise<void>
    {
        auto state = state_;
        auto& sink = transfer_.sink_;
        auto job = [state, &sink]()
        {
            while (true)
            {
                std::pair<std::uint64_t, std::string> item;
                {
                    std::lock_guard lock(state->mutex_);
                    if (state->queue_.empty())
                        return;
                    item = std::move(state->queue_.front());
                    state->queued_bytes_ -= item.second.capacity();
                    state->queue_.pop_front();
                }
                sink.append(item.first, item.second, state->max_chunk_);
                std::lock_guard lock(state->mutex_);
                item.second.clear();
                if (state->pool_bytes_ + item.second.capacity() <= State::max_bytes)
                {
                    state->pool_bytes_ += item.second.capacity();
                    state->pool_.push_back(std::move(item.second));
                }
            }
        };
        try
        {
            co_await work::run(transfer_.workers_, work::WorkKind::file, job,
                               transfer_.options_.stop_);
        }
        catch (...)
        {
            std::lock_guard lock(state->mutex_);
            if (!state->error_)
                state->error_ = std::current_exception();
        }
        transfer_.progress("receiving");
    }

    auto DownloadPipe::push(std::uint64_t offset, std::string bytes) -> cobalt::task<void>
    {
        if (!transfer_.header_ ||
            (transfer_.range_end_ &&
             (offset > transfer_.range_end_ || bytes.size() > transfer_.range_end_ - offset)))
            throw std::runtime_error("Missing download header");
        if (transfer_.options_.flow_.limited())
            co_await transfer_.options_.flow_.consume(bytes.size(), transfer_.options_.stop_);
        std::size_t queued_bytes{};
        {
            std::lock_guard lock(state_->mutex_);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
            queued_bytes = state_->queued_bytes_;
        }
        if (queued_bytes >= State::max_bytes && active_)
        {
            co_await *active_;
            active_.reset();
            std::lock_guard lock(state_->mutex_);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
        }
        bool need_spawn = false;
        {
            std::lock_guard lock(state_->mutex_);
            state_->queued_bytes_ += bytes.capacity();
            state_->queue_.emplace_back(offset, std::move(bytes));
            need_spawn = !active_.has_value();
        }
        if (active_ && active_->ready())
        {
            co_await *active_;
            active_.reset();
            std::lock_guard lock(state_->mutex_);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
            need_spawn = !state_->queue_.empty();
        }
        if (need_spawn)
        {
            const auto executor = co_await cobalt::this_coro::executor;
            active_.emplace(drain(asio::executor_arg, executor));
        }
    }

    auto DownloadPipe::flush() -> cobalt::task<void>
    {
        while (true)
        {
            if (active_)
            {
                co_await *active_;
                active_.reset();
            }
            std::lock_guard lock(state_->mutex_);
            if (state_->error_)
                std::rethrow_exception(state_->error_);
            if (state_->queue_.empty())
                break;
            const auto executor = co_await cobalt::this_coro::executor;
            active_.emplace(drain(asio::executor_arg, executor));
        }
    }

    static auto receiveDelta(pro::proxy_view<DownloadTransport> transport, DownloadTransfer& x)
        -> cobalt::task<void>
    {
        const auto stop = x.options_.stop_;
        x.progress("signing");
        auto sign = [&] { return x.sink_.signatures(); };
        auto query = co_await work::run(x.workers_, work::WorkKind::file, sign, stop);
        x.progress("matching");
        if (x.options_.flow_.limited())
            co_await x.options_.flow_.consume(query.signatures_.size(), stop);
        auto reply = co_await transport->plan(x, query);
        if (x.options_.flow_.limited())
            co_await x.options_.flow_.consume(reply.instructions_.size(), stop);
        auto prepare = [&] { return x.sink_.plan(query, reply); };
        auto plan = co_await work::run(x.workers_, work::WorkKind::file, prepare, stop);
        if (plan.ops_.empty())
        {
            co_await transport->receive(x);
            co_return;
        }
        utils::delta::DeltaCursor cursor(plan);
        cursor.seek(x.sink_.received());
        while (auto op = cursor.next(plan.size_))
        {
            if (op->copy_)
            {
                while (op->length_)
                {
                    auto n = std::min<std::uint64_t>(op->length_, checkpoint_bytes);
                    auto copy = [&] { x.sink_.copy(op->source_offset_, n); };
                    co_await work::run(x.workers_, work::WorkKind::file, copy, stop);
                    x.progress("rebuilding");
                    op->source_offset_ += n;
                    op->length_ -= n;
                }
            }
            else
            {
                x.header_ = false;
                x.range_start_ = op->output_offset_;
                x.range_end_ = x.range_start_ + op->length_;
                co_await transport->receive(x);
                if (!x.header_ || x.sink_.received() != x.range_end_)
                    throw std::runtime_error("Incomplete delta range");
                x.range_end_ = 0;
            }
        }
        x.header_ = true;
    }

    auto runDownload(pro::proxy_view<DownloadTransport> transport, DownloadTransfer& x)
        -> cobalt::task<client::DownloadResult>
    {
        const auto active = x.workers_.trackTransfer();
        const auto stop = x.options_.stop_;
        const auto& r = x.sink_.record();
        auto setup = [&] { x.sink_.prepare(); };
        auto complete = [&] { x.sink_.finish(); };
        for (unsigned retries = 0;; ++retries)
        {
            x.header_ = false;
            co_await work::run(x.workers_, work::WorkKind::file, setup, stop);
            if (r.state_ == "DOWNLOADED")
                co_return r;
            std::exception_ptr failure;
            bool stale = false, retry = false;
            try
            {
                x.range_end_ = 0;
                if (r.delta_.enabled_)
                    co_await receiveDelta(transport, x);
                else
                    co_await transport->receive(x);
                if (!x.header_)
                    throw std::runtime_error("Missing download header");
                co_await work::run(x.workers_, work::WorkKind::file, complete, stop);
                co_return r;
            }
            catch (const DownloadRetryable&)
            {
                failure = std::current_exception();
                retry = retries < 3 &&
                        (!x.header_ ||
                         (x.options_.mode_ != client::ResumeMode::off && !r.version_.empty()));
            }
            catch (const FileChanged&)
            {
                stale = true;
                failure = std::current_exception();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            auto close = [&] { x.sink_.pause(stale); };
            co_await work::run(x.workers_, work::WorkKind::file, close);
            if (!retry || stop.stop_requested())
                std::rethrow_exception(failure);
            x.progress("retrying");
            boost::asio::steady_timer timer(co_await cobalt::this_coro::executor);
            for (unsigned i = 0; i < (10U << retries) && !stop.stop_requested(); ++i)
            {
                timer.expires_after(std::chrono::milliseconds(50));
                co_await timer.async_wait(cobalt::use_op);
            }
        }
    }
} // namespace netdisk::service::transfer
