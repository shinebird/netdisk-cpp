#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/client/FileReuse.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"

#include <chrono>
#include <memory>
#include <vector>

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
    auto fileReuse(const client::ClientOptions& options, unsigned jobs,
                   service::transfer::Direction direction) -> client::FileReuse;

    // Each strand uses one slot. A child never outlives its progress display.
    template <typename Client> struct TransferLane
    {
            Display progress_;
            std::unique_ptr<Client> child_;

            auto start(const Client& parent) -> Client&
            {
                progress_ = {};
                if (!child_)
                    child_ = parent.fork(std::ref(progress_));
                return *child_;
            }
    };
    class TransferRuntime
    {
            boost::asio::io_context io_{1};
            std::stop_source stop_;
            client::ClientOptions& options_;

        public:
            core::work::WorkManager workers_;
            TransferRuntime(client::ClientOptions& options, const std::string& mode,
                            bool download = false, unsigned jobs = 1);
            ~TransferRuntime();
            auto run(boost::cobalt::task<void> task) -> int;
            auto runJobs(unsigned count, std::size_t size,
                         std::function<boost::cobalt::task<void>(unsigned, std::size_t)> job)
                -> boost::cobalt::task<void>;
    };
} // namespace netdisk::tools
