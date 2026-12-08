#pragma once

#include "netdisk-cpp/core/http/Types.hpp"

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
                    core::http::SSLSocketType& stream, boost::beast::flat_buffer& buffer)
        -> boost::cobalt::task<std::pair<core::http::Request, bool>>;
} // namespace netdisk::service::http
