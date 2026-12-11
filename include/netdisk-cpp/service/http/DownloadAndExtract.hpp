#pragma once

#include "netdisk-cpp/core/http/Config.hpp"

#include "netdisk-cpp/service/http/TransferSession.hpp"

#include <filesystem>

namespace netdisk::service::http
{
    struct ExtractionRequest
    {
            std::string source_;
            std::filesystem::path destination_;
            std::string proxy_;
            std::string port_;
    };
    auto downloadAndExtract(const ExtractionRequest&, core::http::Config&,
                            std::shared_ptr<TransferSession>) -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
