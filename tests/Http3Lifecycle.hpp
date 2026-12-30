#pragma once

#include "netdisk-cpp/utils/ssl/TrustStore.hpp"

#include <string>

#include <boost/cobalt/task.hpp>

auto testHttp3Lifecycle(const std::string& cert, const std::string& key,
                        const netdisk::utils::ssl::TrustStore& trust, unsigned limit, bool soak)
    -> boost::cobalt::task<void>;

auto runHttp3FaultServer(const char* cert, const char* key, std::string mode) -> int;
