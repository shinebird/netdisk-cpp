#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"

namespace netdisk::client
{
    // Run on an Asio strand. Keep both client and workers alive until completion.
    class UploadClient
    {
            ClientOptions options_;
            core::work::WorkManager& workers_;
            std::string token_;

        public:
            UploadClient(ClientOptions options, core::work::WorkManager& workers);
            auto login(std::string password) -> boost::cobalt::task<void>;
            auto execute(Request request) -> boost::cobalt::task<Result>;
    };
} // namespace netdisk::client
