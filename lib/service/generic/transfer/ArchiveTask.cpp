#include "netdisk-cpp/service/generic/transfer/ArchiveTask.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"

#include <exception>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace cobalt = boost::cobalt;

    ArchiveTransfer::ArchiveTransfer(const client::ClientOptions& options,
                                     core::work::WorkManager& workers,
                                     const client::DownloadRequest& request)
        : options_(options), workers_(workers), request_(request.archive_.value().request_),
          sink_(options, request)
    {
        if (options.mode_ == client::ResumeMode::required)
            throw std::invalid_argument("Generated archives cannot be resumed");
        auto plan = selectArchive(request_);
        if (!plan)
            throw std::invalid_argument("Invalid archive selection or compression settings");
        plan_ = std::move(*plan);
        filename_ = request.archive_->name_;
        filename_ += plan_.profile_->extension_;
    }

    void ArchiveTransfer::progress() const
    {
        if (options_.progress_)
            options_.progress_({"receiving", {}, filename_, sink_.received(), 0, 0, true});
    }

    void ArchiveTransfer::accept(std::string_view method, std::string_view codec, int level)
    {
        if (header_ || method != plan_.profile_->method_ || codec != plan_.profile_->codec_ ||
            level != plan_.level_)
            throw std::runtime_error("Unexpected archive header");
        header_ = true;
        progress();
    }

    auto ArchiveTransfer::write(std::uint64_t offset, std::string_view data) -> cobalt::task<void>
    {
        if (!header_)
            throw std::runtime_error("Missing archive header");
        auto append = [&] { sink_.appendArchive(offset, data); };
        co_await work::run(workers_, work::WorkKind::file, append, options_.stop_);
        progress();
    }

    auto runArchive(pro::proxy_view<ArchiveTransport> transport, ArchiveTransfer& x)
        -> cobalt::task<client::DownloadResult>
    {
        const auto active = x.workers_.trackTransfer();
        const auto stop = x.options_.stop_;
        auto setup = [&] { x.sink_.beginArchive(x.filename_); };
        auto finish = [&]
        {
            if (!x.sink_.received())
                throw std::runtime_error("Empty archive response");
            x.sink_.finish();
        };
        std::exception_ptr failure;
        try
        {
            co_await work::run(x.workers_, work::WorkKind::file, setup, stop);
            co_await transport->receive(x);
            // The protocol adapter has checked the terminating chunk or final RPC status.
            co_await work::run(x.workers_, work::WorkKind::file, finish, stop);
            co_return x.sink_.record();
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        auto cleanup = [&] { x.sink_.discard(); };
        co_await work::run(x.workers_, work::WorkKind::file, cleanup);
        std::rethrow_exception(failure);
    }
} // namespace netdisk::service::transfer
