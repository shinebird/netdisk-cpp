#pragma once

#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

#include <boost/json/object.hpp>

namespace netdisk::service::http
{
    auto taskUpdate(transfer::TransferTaskService& tasks, std::int64_t owner, std::string id,
                    transfer::TaskKind kind) -> boost::cobalt::task<boost::json::object>;
    auto taskListMessage(const transfer::TaskListUpdate& update, std::uint64_t sequence)
        -> boost::json::object;
    auto taskMessage(const transfer::TaskSnapshot& item) -> boost::json::object;
} // namespace netdisk::service::http
