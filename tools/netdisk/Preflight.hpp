#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <iostream>
namespace netdisk::tools
{
    inline auto outputPreflight(const service::transfer::PreflightReport& report) -> int
    {
        std::cout << boost::json::serialize(service::http::encodeReport(report)) << '\n';
        return report.errors_ ? 1 : report.incomplete_ ? 2 : 0;
    }
} // namespace netdisk::tools
