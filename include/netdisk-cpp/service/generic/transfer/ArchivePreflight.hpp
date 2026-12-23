#pragma once

#include "netdisk-cpp/service/generic/transfer/DeltaPreflight.hpp"

#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferEstimate.hpp"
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
    enum class PreflightMode : std::uint8_t
    {
        metadata,
        content
    };
    using Indexes = std::vector<std::uint32_t>;
    struct ContentDigest
    {
            std::uint32_t index_{};
            std::string hash_, error_;
            std::uint64_t read_{};
    };
    using Digests = std::vector<ContentDigest>;
    struct ContentEstimate
    {
            utils::compression::ArchiveCounts created_, identical_, different_, unresolved_;
            std::uint64_t source_read_{}, destination_read_{};
            bool complete_{true};
    };
    struct ContentFile
    {
            std::filesystem::path path_;
            std::string version_;
    };
    struct ManifestEntry
    {
            std::string name_, kind_, target_;
            std::uint64_t size_{};
            // Local metadata stays on the scanning side. Never encode it in a manifest.
            std::optional<ContentFile> local_;
            char action_{};
            std::string digest_;
            std::uint64_t existing_size_{};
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
            std::optional<ContentEstimate> content_;
            std::optional<DeltaEstimate> delta_;
            std::uint64_t retained_files_{}, retained_bytes_{};
            std::string batch_token_;
            Indexes candidates_;
            void validateContent(std::uint64_t files, std::uint64_t bytes) const;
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
            PreflightMode mode_{};
    };
    struct PreflightBatch
    {
            Manifest entries_;
            std::optional<PreflightReport> summary_;
            std::uint64_t scanned_{};
            std::string token_;
            std::optional<Digests> digests_;
    };
    using ManifestSink = std::function<boost::cobalt::task<void>(const Manifest&)>;
    struct IncrementalFrame;
    struct RemotePreflight
    {
            std::string session_id_;
            bool content_{};
            Indexes selected_;
            std::function<boost::cobalt::task<void>(const Digests&)> receive_digests_;
            std::string batch_token_;
            Digests reply_;
            std::uint64_t exchange_bytes_{}, encoded_pages_{};
            virtual auto probe(const FileProbe&) -> boost::cobalt::task<FileProbeReply>
            {
                throw std::logic_error("File preflight not supported");
            }
            virtual ~RemotePreflight() = default;
            virtual auto exchange(std::string_view action, const IncrementalFrame&)
                -> boost::cobalt::task<IncrementalFrame> = 0;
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
            bool content_{}, incremental_{};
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
            explicit PreflightScan(ArchiveRequest selection, PreflightSession* progress = nullptr,
                                   bool content = false, bool incremental = false)
                : selection_(std::move(selection)), content_(content), incremental_(incremental),
                  progress_(progress)
            {
            }
            PreflightScan(const PreflightScan&) = delete;
            PreflightScan& operator=(const PreflightScan&) = delete;
            auto next(std::stop_token stop) -> PreflightBatch;
    };
    struct ContentProbe
    {
            PreflightReport report_;
            Manifest entries_;
    };
    auto inspectDestination(const DestinationCheck& request, const Manifest& entries, bool restore,
                            std::stop_token stop, Manifest* targets = nullptr,
                            bool incremental = false) -> PreflightReport;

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
