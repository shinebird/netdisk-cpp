#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <future>
#include <vector>

#include <boost/asio/readable_pipe.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::utils::compression
{
    // Destruction closes the pipe and releases a producer blocked by backpressure.
    class ArchiveStream
    {
        public:
            ArchiveStream(const std::filesystem::path& source, const ArchiveProfile& profile,
                          int level, const core::work::WorkPermit& permit,
                          const boost::cobalt::executor& executor);
            ArchiveStream(std::vector<ArchiveInput> inputs, const ArchiveProfile& profile,
                          int level, const core::work::WorkPermit& permit,
                          const boost::cobalt::executor& executor, ExtractionProgress progress = {},
                          TarBlockSize tar_block_size = TarBlockSize::regular);
            // Only the reader's strand may close the pipe.
            void cancel() noexcept;
            auto read(std::span<char> output) -> boost::cobalt::task<std::size_t>;

        private:
            boost::asio::readable_pipe input_;
            std::shared_future<void> completion_;
    };
} // namespace netdisk::utils::compression
