#pragma once

#include "netdisk-cpp/service/generic/transfer/DownloadRange.hpp"

namespace netdisk::service::http::detail
{
    using transfer::FileRange;
    using transfer::parseNumber;
    using transfer::selectRange;
} // namespace netdisk::service::http::detail
