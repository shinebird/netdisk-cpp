#pragma once

#include "netdisk-cpp/core/http/detail/ChunkBuffer.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUploadTask.hpp"
#include "netdisk-cpp/utils/ssl/ClientTLS.hpp"

#include <boost/asio/write.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::http
{
    auto checkArchivePeer(const transfer::ArchiveUploadTransfer& x, const std::string& token)
        -> boost::cobalt::task<void>;

    inline auto writeArchiveFrame(utils::ssl::ClientTLS::Stream& stream,
                                  core::http::detail::ChunkBuffer& buffer, std::size_t size)
    {
        auto frame = buffer.frame(size);
        return boost::asio::async_write(
            stream, frame, core::http::detail::WriteRemaining{frame.size()}, boost::cobalt::use_op);
    }
} // namespace netdisk::service::http
