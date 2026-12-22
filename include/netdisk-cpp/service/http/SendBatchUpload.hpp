#pragma once
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/service/http/TransferProxy.hpp"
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
            TransferProxy proxy_;
            std::vector<std::filesystem::path> paths_;
            const utils::compression::ArchiveProfile* profile_{};
            int level_{};
            bool java_compatible_{};
    };
    auto loginUploadPeer(std::string host, std::string username, std::string password,
                         TransferProxy proxy, bool query_capabilities, core::http::Config& config)
        -> boost::cobalt::task<std::string>;
    auto sendBatchUpload(const BatchUploadRequest&, core::http::Config&,
                         std::shared_ptr<TransferSession>) -> boost::cobalt::task<void>;
    auto sendBatchUpload(const BatchUploadRequest&, core::http::Config&,
                         std::shared_ptr<TransferSession>, core::work::WorkPermit&)
        -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
