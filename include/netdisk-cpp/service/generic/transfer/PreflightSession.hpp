#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"

#include <chrono>
#include <memory>
#include <unordered_map>

namespace netdisk::service::transfer
{
    struct PreflightProgress
    {
            std::string id_, kind_, state_{"RESERVED"}, phase_{"preparing"};
            std::uint64_t sequence_{1}, enumerated_{}, scanned_{}, checked_{}, files_{},
                directories_{}, hard_{}, symbolic_{}, logical_{}, payload_{}, warnings_{},
                errors_{};
            bool remote_unconfirmed_{};
            std::uint32_t content_version_{1};
            std::uint64_t candidate_files_{}, candidate_bytes_{}, compared_files_{},
                source_hashed_bytes_{}, destination_hashed_bytes_{};
            auto terminal() const -> bool;
    };
    using ProgressSink = std::function<void(const PreflightProgress&)>;
    struct SessionError : std::runtime_error
    {
            bool missing_;
            explicit SessionError(bool missing)
                : std::runtime_error(missing ? "Unknown preflight"
                                             : "Preflight already used or kind mismatch"),
                  missing_(missing)
            {
            }
    };
    class PreflightSession
    {
            friend class PreflightRegistry;
            friend class PreflightRun;
            using Clock = std::chrono::steady_clock;
            mutable std::mutex mutex_;
            PreflightProgress data_;
            ProgressSink sink_;
            std::uint64_t source_errors_{}, source_warnings_{}, destination_errors_{},
                destination_warnings_{};
            void combineIssues();
            Clock::time_point expires_{Clock::now() + std::chrono::seconds(30)};
            std::stop_source stop_;
            std::optional<PreflightPermit> permit_;
            std::unique_ptr<ContentProbe> pending_;
            std::string offer_;
            Indexes allowed_;
            std::uint64_t live_source_{}, live_destination_{};
            std::function<void()> wake_;
            std::optional<Indexes> selected_;
            void update(std::string_view phase, const PreflightReport* report = nullptr);
            auto finish(std::string_view state, const PreflightReport* report = nullptr) -> bool;

        public:
            PreflightSession() = default;
            explicit PreflightSession(ProgressSink sink) : sink_(std::move(sink))
            {
                data_.kind_ = "upload";
                data_.state_ = "RUNNING";
            }
            auto snapshot() const -> PreflightProgress;
            void cancel();
            void content(std::string_view phase, std::uint64_t files = 0, std::uint64_t bytes = 0,
                         std::uint64_t source = 0, std::uint64_t destination = 0,
                         std::uint64_t compared = 0);
            auto offer(const Manifest& entries) -> std::string;
            void select(const std::string& token, Indexes indexes);
            auto selection() -> boost::cobalt::task<Indexes>;
            void touch();
            void planning(bool resolving, std::size_t count);
            void scan(const PreflightReport& report);
            void checking(std::size_t count, const PreflightReport& destination);
            void destinationProgress(std::uint64_t base, std::uint64_t bytes);
            void remote(const PreflightProgress& progress);
            void unconfirmed();
    };
    class PreflightRegistry
    {
            struct Entry
            {
                    std::int64_t owner_;
                    std::shared_ptr<PreflightSession> session_;
            };
            std::mutex mutex_;
            std::unordered_map<std::string, Entry> sessions_;
            bool draining_{};
            std::multiset<std::int64_t> watchers_;
            void purge();

        public:
            auto open(std::int64_t owner, std::string_view kind) -> PreflightProgress;
            auto find(std::int64_t owner, const std::string& id)
                -> std::shared_ptr<PreflightSession>;
            auto subscribe(std::int64_t owner) -> bool;
            void unsubscribe(std::int64_t owner);
            void drain();
    };
    class PreflightRun
    {
            std::shared_ptr<PreflightSession> session_;
            bool parked_{};
            std::optional<std::stop_callback<std::function<void()>>> cancel_;

        public:
            PreflightRun(PreflightRegistry&, PreflightBudget&, std::int64_t owner,
                         std::string_view kind, const std::string& id, std::stop_token parent,
                         const std::string& resume = {});
            std::unique_ptr<ContentProbe> probe_;
            auto park(std::unique_ptr<ContentProbe> probe) -> PreflightReport;
            ~PreflightRun();
            auto token() const -> std::stop_token { return session_->stop_.get_token(); }
            auto progress() const -> PreflightSession& { return *session_; }
            void complete(const PreflightReport&);
    };
} // namespace netdisk::service::transfer
