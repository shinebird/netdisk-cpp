#pragma once

#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/http/Types.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <cstdint>
#include <filesystem>
#include <utility>

#include <boost/asio/thread_pool.hpp>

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
                    core::http::SSLSocketType& stream, boost::beast::flat_buffer& buffer)
        -> boost::cobalt::task<std::pair<core::http::Request, bool>>;

    auto receiveBatchArchive(core::http::StreamSource source, std::filesystem::path destination,
                             std::string method, boost::asio::thread_pool& workers,
                             utils::compression::FileStarted file_started = {},
                             utils::compression::ExtractionProgress progress = {})
        -> boost::cobalt::task<boost::beast::http::status>;
} // namespace netdisk::service::http
