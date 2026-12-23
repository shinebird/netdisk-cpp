#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"
#include "netdisk-cpp/utils/filesystem/FileLinks.hpp"

#include <functional>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_set>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    constexpr std::size_t manifest_batch = 256, manifest_bytes = 256 * 1024, issue_limit = 100,
                          issue_group_limit = 64, issue_path_limit = 256;
    struct ManifestEntry
    {
            std::string name_, kind_, target_;
            std::uint64_t size_{};
    };
    using Manifest = std::vector<ManifestEntry>;
    enum class IssueOrigin : std::uint8_t
    {
        source,
        destination,
        transfer,
        unknown
    };
    auto issueOriginName(IssueOrigin origin) -> std::string_view;
    auto parseIssueOrigin(std::string_view name) -> IssueOrigin;

    struct PreflightIssue
    {
            std::string severity_, code_, entry_;
            IssueOrigin origin_{IssueOrigin::unknown};
            std::optional<utils::filesystem::EntryKind> expected_, actual_;
            std::optional<std::uint32_t> conflict_segment_;
            bool entry_omitted_{};
            auto key() const { return std::tie(origin_, severity_, code_); }
    };
    struct PreflightIssueGroup
    {
            IssueOrigin origin_{IssueOrigin::unknown};
            std::string severity_, code_;
            std::uint64_t count_{}, retained_{};
            auto key() const { return std::tie(origin_, severity_, code_); }
    };
    struct ComparisonEstimate
    {
            utils::compression::ArchiveConflictPolicy policy_{};
            std::uint64_t candidates_{}, bytes_{}, replaced_{};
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
            std::vector<PreflightIssueGroup> groups_;
            bool groups_complete_{true};
            std::optional<utils::compression::ArchiveSkipStats> estimated_skipped_;
            std::optional<std::uint64_t> estimated_write_;
            std::optional<ComparisonEstimate> comparison_;
            std::optional<std::uint64_t> minimum_write_, maximum_write_, matched_write_,
                created_files_;
            void validateEstimate() const;
            std::uint64_t omitted_paths_{};
            auto omittedIssues() const -> std::uint64_t;
            void issue(IssueOrigin origin, std::string code, std::string entry = {},
                       bool warning = false);
            void issue(PreflightIssue item);
            void validateIssues(bool legacy);
            void merge(const PreflightReport& destination);
            void finish(bool copy);
            auto status() const -> std::string_view;

        private:
            auto groupFor(IssueOrigin origin, const std::string& severity, const std::string& code)
                -> PreflightIssueGroup*;
            void retain(const PreflightIssue& item, PreflightIssueGroup& group);
    };
    struct DestinationCheck
    {
            std::string directory_, method_, codec_;
            std::optional<int> level_;
            utils::compression::ArchiveLinks links_{};
            utils::compression::ArchiveConflictPolicy conflict_{};
            bool save_{};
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
