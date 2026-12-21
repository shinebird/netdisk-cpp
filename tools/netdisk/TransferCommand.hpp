#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <chrono>

#include <boost/asio/io_context.hpp>

namespace netdisk::tools
{
    auto stateDirectory(const char* name) -> std::filesystem::path;
    auto password(bool pipe) -> std::string;
    class Display
    {
            using Clock = std::chrono::steady_clock;
            Clock::time_point start_{}, last_{};
            std::uint64_t base_{}, confirmed_{};
            bool initialized_{};

        public:
            void operator()(const client::Progress& p);
    };
    class TransferRuntime
    {
            boost::asio::io_context io_{1};
            std::stop_source stop_;

        public:
            core::work::WorkManager workers_;
            TransferRuntime(client::ClientOptions& options, const std::string& mode);
            auto run(boost::cobalt::task<void> task) -> int;
    };
} // namespace netdisk::tools
