#pragma once

#include <atomic>
#include <memory>
#include <stop_token>
#include <string>

#include <boost/asio/io_context.hpp>
#include <boost/cobalt/task.hpp>
#include <boost/lockfree/spsc_value.hpp>

namespace netdisk::service::http
{
    enum class TransferKind
    {
        download,
        upload
    };
    struct TransferFile
    {
            std::string name_;
            std::int64_t size_;
            std::uint64_t id_;
            std::atomic_uint64_t written_{};
    };

    struct TransferSession
    {
            std::atomic_bool running_{};
            std::stop_source stop_;
            // The archive worker publishes. Only the session registry strand reads.
            boost::lockfree::spsc_value<std::shared_ptr<TransferFile>,
                                        boost::lockfree::allow_multiple_reads<true>>
                file_;
            std::atomic_uint64_t total_{};
            std::atomic_int64_t count_{-1};
            std::atomic_int64_t received_{};
    };

    void stopTransfers(boost::asio::io_context& context);
    auto transferSession(TransferKind kind, std::int64_t owner, std::int64_t id, bool create)
        -> boost::cobalt::task<std::shared_ptr<TransferSession>>;
    struct TransferSnapshot
    {
            std::shared_ptr<TransferFile> file_;
            std::uint64_t total_{};
            std::int64_t count_{-1};
            std::int64_t received_{};
    };
    auto transferSnapshot(TransferKind kind, std::int64_t owner, std::int64_t id)
        -> boost::cobalt::task<TransferSnapshot>;

} // namespace netdisk::service::http
