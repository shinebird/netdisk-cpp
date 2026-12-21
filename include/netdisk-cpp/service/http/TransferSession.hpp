#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

#include <cstdint>
#include <memory>

#include <boost/asio/io_context.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::http
{
    enum class TransferKind
    {
        download,
        upload
    };
    using TransferFile = transfer::TransferFile;
    using TransferSession = transfer::TaskSession;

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
