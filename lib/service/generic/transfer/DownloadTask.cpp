#include "netdisk-cpp/service/generic/transfer/DownloadTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/delta/DeltaCursor.hpp"

#include <algorithm>
#include <chrono>
#include <exception>

#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::transfer
{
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
