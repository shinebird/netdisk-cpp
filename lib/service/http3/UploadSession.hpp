#pragma once

#include "DownloadSession.hpp"

namespace netdisk::service::http3
{
    struct UploadSession : DownloadSession
    {
            using DownloadSession::DownloadSession;
    };
} // namespace netdisk::service::http3
