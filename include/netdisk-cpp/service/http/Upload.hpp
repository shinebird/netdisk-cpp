#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/Types.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <cstdint>
#include <filesystem>
#include <utility>

namespace netdisk::service::http
{
    struct UploadOptions
    {
            std::filesystem::path target_;
            std::uint64_t size_;
            bool confirmed_;
    };

    auto uploadFile(const UploadOptions& options,
                    boost::beast::http::request_parser<boost::beast::http::empty_body>& header,
                    core::http::SSLSocketType& stream, boost::beast::flat_buffer& buffer,
                    core::work::WorkManager& workers, std::int64_t owner)
        -> boost::cobalt::task<std::pair<core::http::Request, bool>>;

    auto receiveBatchArchive(core::http::StreamSource source, std::filesystem::path destination,
                             std::string method, const core::work::WorkPermit& permit,
                             utils::compression::FileStarted file_started = {},
                             utils::compression::ExtractionProgress progress = {})
        -> boost::cobalt::task<boost::beast::http::status>;
} // namespace netdisk::service::http
