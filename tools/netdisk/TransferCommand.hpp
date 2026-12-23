#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <chrono>

#include <boost/asio/io_context.hpp>
#include <boost/json/object.hpp>
#include <boost/program_options.hpp>

namespace netdisk::tools
{
    void describeDelta(boost::json::object& doc, const repository::FileDeltaRecord& delta);
    void addNetworkOptions(boost::program_options::options_description& desc, bool control = false);
    void readNetworkOptions(client::ClientOptions& options,
                            const boost::program_options::variables_map& vm, bool control = false);
    void readProxyPassword(client::ClientOptions& options, bool pipe);
    auto stateDirectory(const char* name) -> std::filesystem::path;
    auto password(bool pipe) -> std::string;
    auto jobCount(const boost::program_options::variables_map& vm, bool ordinary,
                  const std::vector<std::string>& sources) -> unsigned;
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
            client::ClientOptions& options_;

        public:
            core::work::WorkManager workers_;
            TransferRuntime(client::ClientOptions& options, const std::string& mode,
                            bool download = false);
            ~TransferRuntime();
            auto run(boost::cobalt::task<void> task) -> int;
            auto runJobs(unsigned count, std::size_t size,
                         std::function<boost::cobalt::task<void>(std::size_t)> job)
                -> boost::cobalt::task<void>;
    };
} // namespace netdisk::tools
