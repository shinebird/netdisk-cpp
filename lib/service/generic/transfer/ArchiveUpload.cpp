#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace compression = utils::compression;
    namespace cobalt = boost::cobalt;
    auto receiveArchive(work::WorkManager& workers, const ArchiveUploadHeader& header,
                        pro::proxy_view<ArchiveUploadSource> source, std::stop_token stop)
        -> cobalt::task<ArchiveReceipt>
    {
        auto root = localPath(header.directory_);
        const auto* profile = compression::findProfile(header.method_, header.codec_);
        if (!root.is_absolute() || !profile ||
            (header.level_ &&
             (*header.level_ < profile->min_level_ || *header.level_ > profile->max_level_)))
            throw UploadError(Issue::invalid, "Invalid archive options");
        if (!compression::validConflictPolicy(header.conflict_, header.links_))
            throw UploadError(Issue::invalid, "Cannot skip and preserve links");
        if (header.links_ != compression::ArchiveLinks::off &&
            !compression::supportsLinks(header.method_))
            throw UploadError(Issue::invalid, "Links require tar");
        detail::ExtractionTarget target{std::move(root), header.method_, header.conflict_};
        target.links_ = header.links_;
        target.plan_ = header.plan_;
        if (target.plan_)
        {
            const auto& goal = target.plan_->target_;
            if (auto recovery = target.plan_->recovery_)
            {
                if (!header.receipt_id_ || goal.directory_ != header.directory_)
                    throw UploadError(Issue::invalid, "Missing receipt or different destination");
                recovery->receipt_ = hex(*header.receipt_id_);
            }
            if (header.method_ != goal.method_ || header.codec_ != goal.codec_ ||
                header.level_.value_or(profile->default_level_) !=
                    goal.level_.value_or(profile->default_level_) ||
                header.conflict_ != goal.conflict_ ||
                header.links_ != compression::ArchiveLinks::off)
                throw UploadError(Issue::invalid, "Incremental profile mismatch");
        }

        std::optional<ArchiveReceiptService::Claim> claim;
        if (header.receipt_id_)
        {
            if (!header.receipts_)
                throw UploadError(Issue::invalid, "Archive receipt service unavailable");
            utils::Sha256 hash;
            for (std::string_view field :
                 {std::string_view(header.directory_), std::string_view(profile->method_),
                  std::string_view(profile->codec_)})
            {
                hash.add(field);
                hash.add(std::string_view("\0", 1));
            }
            hash.add(std::to_string(header.level_.value_or(profile->default_level_)));
            hash.add(header.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite
                         ? "Y"
                         : "N");
            if (header.conflict_ == utils::compression::ArchiveConflictPolicy::skip)
                hash.add("conflict1-skip");
            else if (comparesExisting(header.conflict_))
                hash.add(comparisonName(header.conflict_));
            if (header.links_ != compression::ArchiveLinks::off)
                hash.add(header.links_ == compression::ArchiveLinks::copy ? "links1-copy"
                                                                          : "links1-strict");
            if (header.plan_)
                hash.add(header.plan_->key_.digest_);
            claim.emplace(*header.receipts_, header.owner_, *header.receipt_id_, hash.digest());
            target.claim_ = &*claim;
        }
        co_return co_await detail::receiveStaged(workers, target, source, stop);
    }
} // namespace netdisk::service::transfer
