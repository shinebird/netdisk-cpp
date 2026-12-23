#pragma once

#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"

namespace netdisk::service::http
{
    inline auto bodyFlow(core::work::WorkManager& workers, std::int64_t owner,
                         transfer::Direction direction) -> transfer::TransferFlow
    {
        auto flow = transfer::admit(workers.transfers_, owner, direction);
        if (!flow)
            throw core::http::TransferBusy{};
        return std::move(*flow);
    }
    inline auto downloadFlow(core::http::Connection& connection, core::http::Config& config)
        -> transfer::TransferFlow
    {
        if (connection.getRequestProxy()->method() == boost::beast::http::verb::head)
            return {};
        return bodyFlow(config.workers(), connection.user_id_, transfer::Direction::send);
    }
    inline auto pacedSource(core::http::StreamSource source, transfer::TransferFlow flow,
                            std::stop_token stop) -> core::http::StreamSource
    {
        return [source = std::move(source), flow = std::move(flow),
                stop](std::span<char> out) mutable -> boost::cobalt::task<std::size_t>
        {
            if (!flow.limited())
                co_return co_await source(out);
            auto grant = co_await flow.acquire(out.size(), stop);
            auto n = co_await source(out.first(grant.size()));
            grant.commit(n);
            co_return n;
        };
    }
} // namespace netdisk::service::http
