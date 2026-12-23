#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"

#include <functional>
#include <mutex>
#include <set>
#include <unordered_set>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    constexpr std::size_t manifest_batch = 256, manifest_bytes = 256 * 1024, issue_limit = 100;
    struct ManifestEntry
    {
            std::string name_, kind_, target_;
            std::uint64_t size_{};
    };
    using Manifest = std::vector<ManifestEntry>;
    struct PreflightIssue
    {
            std::string severity_, code_, entry_;
    };
    struct PreflightReport
    {
            std::uint64_t directories_{}, files_{}, symbolic_{}, hard_{}, logical_{}, payload_{},
                saved_{}, potential_{}, skipped_{}, fallback_{};
            std::uint64_t errors_{}, warnings_{}, scanned_{};
            std::optional<std::uint64_t> available_;
            bool source_{}, destination_{}, capabilities_{}, space_{}, incomplete_{}, truncated_{},
                potential_known_{true};
            std::vector<PreflightIssue> issues_;
            void issue(std::string code, std::string entry = {}, bool warning = false);
            void merge(const PreflightReport& destination);
            void finish(bool copy);
            auto status() const -> std::string_view;
    };
    struct DestinationCheck
    {
            std::string directory_, method_, codec_;
            std::optional<int> level_;
            utils::compression::ArchiveLinks links_{};
            bool confirmed_{}, save_{};
    };
    struct PreflightBatch
    {
            Manifest entries_;
            std::optional<PreflightReport> summary_;
            std::uint64_t scanned_{};
    };
    using ManifestSink = std::function<boost::cobalt::task<void>(const Manifest&)>;
    struct RemotePreflight
    {
            std::string session_id_;
            virtual ~RemotePreflight() = default;
            virtual auto scan(const ArchiveRequest&, const ManifestSink&)
                -> boost::cobalt::task<PreflightReport> = 0;
            virtual auto inspect(const DestinationCheck&, const Manifest&)
                -> boost::cobalt::task<PreflightReport> = 0;
    };
    auto unavailablePreflight(std::string code) -> PreflightReport;
    auto linkMode(utils::compression::ArchiveLinks mode) -> std::string;
    auto linkMode(std::string_view name) -> utils::compression::ArchiveLinks;
    class PreflightSession;
    class PreflightScan
    {
            ArchiveRequest selection_;
            PreflightSession* progress_;
            std::optional<ArchivePlan> plan_;
            std::optional<utils::compression::ArchiveEnumeration> cursor_;
            std::unordered_set<std::string> ids_;
            std::size_t budget_{};
            PreflightReport report_;
            std::optional<ManifestEntry> pending_;
            bool done_{};
            void prepare(std::stop_token stop);
            auto inspect(const utils::compression::ArchiveInput& input)
                -> std::optional<ManifestEntry>;

        public:
            explicit PreflightScan(ArchiveRequest selection, PreflightSession* progress = nullptr)
                : selection_(std::move(selection)), progress_(progress)
            {
            }
            PreflightScan(const PreflightScan&) = delete;
            PreflightScan& operator=(const PreflightScan&) = delete;
            auto next(std::stop_token stop) -> PreflightBatch;
    };
    auto inspectDestination(const DestinationCheck& request, const Manifest& entries, bool restore,
                            std::stop_token stop) -> PreflightReport;

    struct PreflightBudget
    {
            std::mutex mutex_;
            std::set<std::int64_t> owners_;
            unsigned destinations_{};
    };
    class PreflightPermit
    {
            PreflightBudget& budget_;
            std::optional<std::int64_t> owner_;

        public:
            explicit PreflightPermit(PreflightBudget& budget,
                                     std::optional<std::int64_t> owner = {});
            ~PreflightPermit();
            PreflightPermit(const PreflightPermit&) = delete;
            PreflightPermit& operator=(const PreflightPermit&) = delete;
    };
} // namespace netdisk::service::transfer
