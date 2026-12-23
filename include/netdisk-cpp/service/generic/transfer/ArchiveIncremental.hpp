#pragma once

#include "netdisk-cpp/repository/generic/ArchiveResumeRepository.hpp"

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"

#include <map>

namespace netdisk::service::transfer
{
    enum class PlanPurpose
    {
        transfer,
        preflight
    };
    struct IncrementalTicket
    {
            std::string id_, ticket_, digest_;
    };
    struct IncrementalFrame
    {
            std::string id_;
            std::uint64_t sequence_{};
            std::string phase_, policy_, method_, codec_;
            std::optional<int> level_;
            std::string directory_;
            std::vector<std::string> paths_;
            std::optional<std::string> base_;
            Manifest entries_;
            Indexes indexes_;
            Digests digests_;
            std::string decisions_, digest_, ticket_, error_;
            unsigned version_{1};
            std::uint32_t index_{};
            std::uint64_t base_size_{};
            std::string page_;
            bool last_{};
            std::shared_ptr<PreflightReport> estimate_;
            std::string resume_id_, resume_tag_, resume_state_, resume_policy_, receipt_id_;
            std::uint64_t retained_files_{}, retained_bytes_{}, generation_{};
            std::int64_t expires_at_ms_{};
            auto hasPage() const -> bool { return index_ || base_size_ || !page_.empty() || last_; }
    };
    class ResumeSession;
    class IncrementalPlan
    {
            PreflightSession session_;
            std::unique_ptr<PreflightScan> scan_;
            ContentProbe batch_;
            std::map<std::filesystem::path, bool, decltype(&archiveNameLess)> names_{
                &archiveNameLess};
            Manifest entries_;
            std::size_t budget_{}, cursor_{};
            std::string next_;
            utils::Sha256 chain_;
            std::string resume_id_, resume_policy_;
            std::optional<utils::Sha256> file_;
            std::string expected_;
            void feed(std::string_view);
            void append(std::string_view actions);
            void verifyFile();
            void skipReused();
            std::map<std::size_t, std::shared_ptr<const utils::delta::DeltaPlan>> patches_;
            std::size_t index_{}, offset_{}, patch_bytes_{};
            std::string buffer_;
            void charge(std::size_t);
            auto advanceDelta(const IncrementalFrame&, std::stop_token) -> IncrementalFrame;
            void finishDelta(std::string_view);

        public:
            IncrementalTicket key_;
            std::uint64_t held_files_{}, held_bytes_{};
            std::shared_ptr<ResumeSession> recovery_;
            ArchiveRequest source_;
            DestinationCheck target_;
            utils::compression::ArchiveIncrementalStats stats_;
            explicit IncrementalPlan(const IncrementalFrame& open);
            ~IncrementalPlan();
            auto source() const -> bool { return bool(scan_); }
            auto advance(core::work::WorkManager&, const IncrementalFrame&, std::stop_token)
                -> boost::cobalt::task<IncrementalFrame>;
            void seal();
            auto estimate(std::stop_token stop) const -> PreflightReport;

            auto sending() const -> std::expected<ArchivePlan, ArchiveError>;
            void bind(utils::compression::ExtractionProgress&);
            void verify(std::stop_token);
    };
    class IncrementalRegistry
    {
            struct State;
            std::mutex mutex_;
            PreflightBudget budget_;
            std::unordered_map<std::string, std::shared_ptr<State>> plans_;
            bool draining_{};
            std::map<repository::ResumeKey, std::weak_ptr<ResumeSession>> receivers_;

            void purge();

        public:
            auto exchange(core::work::WorkManager&, std::int64_t owner, std::string_view action,
                          const IncrementalFrame&, std::stop_token)
                -> boost::cobalt::task<IncrementalFrame>;
            auto consume(std::int64_t owner, const IncrementalTicket&, bool source)
                -> std::shared_ptr<IncrementalPlan>;
            void drain();
            bool resume_enabled_{};
            bool allow_receive_{};
            repository::ArchiveResumeStore store_;
            void recover();
            void cleanup();
    };
} // namespace netdisk::service::transfer
