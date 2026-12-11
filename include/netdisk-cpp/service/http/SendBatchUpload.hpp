#pragma once
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/service/http/TransferSession.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <vector>

namespace netdisk::service::http
{
    struct BatchUploadRequest
    {
            std::string host_;
            std::string username_;
            std::string token_;
            std::string destination_;
            std::string proxy_;
            std::string port_;
            std::vector<std::filesystem::path> paths_;
            const utils::compression::ArchiveProfile* profile_{};
            int level_{};
    };
    auto sendBatchUpload(const BatchUploadRequest&, core::http::Config&,
                         std::shared_ptr<TransferSession>) -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
