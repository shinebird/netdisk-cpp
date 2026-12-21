#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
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
        detail::ExtractionTarget target{std::move(root), header.method_, header.confirmed_};
        co_return co_await detail::receiveStaged(workers, target, source, stop);
    }
} // namespace netdisk::service::transfer
