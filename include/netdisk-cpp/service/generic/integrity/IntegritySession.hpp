#pragma once
#include "netdisk-cpp/service/generic/integrity/IntegrityScan.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"

namespace netdisk::service::integrity
{
    using Clock = std::chrono::steady_clock;
    using Partner = transfer::TaskRequest;
    class Session
    {
            friend class Registry;
            friend class Run;
            std::mutex mutex_;
            Progress info_;
            Clock::time_point expires_{Clock::now() + std::chrono::seconds(30)}, renew_until_{};
            std::stop_source stop_;
            std::optional<transfer::PreflightPermit> permit_;
            std::unique_ptr<Tree> pending_;
            std::string manifest_;
            void finish(std::string_view state, std::string_view result);

        public:
            auto status(bool extend = false) -> Progress;
            void cancel();
    };
    class Registry
    {
            std::mutex mutex_;
            std::map<std::pair<std::int64_t, std::string>, std::shared_ptr<Session>> sessions_;
            bool draining_{};
            void purge();

        public:
            std::function<cobalt::task<void>(Context&, const Request&, Partner, std::int64_t)>
                peer_;
            auto open(std::int64_t owner) -> Progress;
            auto find(std::int64_t owner, const std::string& id) -> std::shared_ptr<Session>;
            void cleanup();
            void drain();
    };
    class Run
    {
            std::shared_ptr<Session> session_;
            bool finished_{}, digest_{};
            unsigned next_{}, sequence_{};
            std::unique_ptr<Tree> tree_;
            std::optional<std::stop_callback<std::function<void()>>> cancel_;

        public:
            Context context_;
            Run(Registry&, transfer::PreflightBudget&, work::WorkManager&, std::int64_t owner,
                const std::string& id, std::stop_token parent,
                const Selection* selection = nullptr);
            ~Run();
            auto start(const std::string& root) -> cobalt::task<void>;
            auto next() -> cobalt::task<Batch>;
            void complete(bool stream);
    };
} // namespace netdisk::service::integrity
