#include "netdisk-cpp/service/generic/transfer/ArchiveReader.hpp"

#include <boost/asio/post.hpp>

namespace netdisk::service::transfer
{
    namespace compression = utils::compression;
    auto ArchivePlan::blockSize() const -> compression::TarBlockSize
    {
        return profile_->method_ == "tar" ? compression::TarBlockSize::medium
                                          : compression::TarBlockSize::regular;
    }

    ArchiveReader::ArchiveReader(ArchivePlan plan, const core::work::WorkPermit& permit,
                                 const boost::cobalt::executor& executor, std::stop_token stop)
        : stream_(std::make_shared<compression::ArchiveStream>(
              std::move(plan.inputs_), *plan.profile_, plan.level_, permit, executor,
              compression::ExtractionProgress{.stop_ = producer_.get_token()}, plan.blockSize())),
          cancel_(stop,
                  [executor, source = producer_, weak = std::weak_ptr(stream_)]() mutable
                  {
                      source.request_stop();
                      boost::asio::post(executor,
                                        [weak]
                                        {
                                            if (auto stream = weak.lock())
                                                stream->cancel();
                                        });
                  })
    {
    }
    ArchiveReader::~ArchiveReader() { producer_.request_stop(); }
    auto ArchiveReader::read(std::span<char> data) -> boost::cobalt::task<std::size_t>
    {
        if (producer_.stop_requested())
            throw core::work::WorkException(core::work::WorkError::cancelled);
        return stream_->read(data);
    }
} // namespace netdisk::service::transfer
