#include "netdisk-cpp/utils/compression/ArchiveStream.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/connect_pipe.hpp>
#include <boost/asio/writable_pipe.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::utils::compression
{
    namespace asio = boost::asio;
    ArchiveStream::ArchiveStream(const std::filesystem::path& source, const ArchiveProfile& profile,
                                 int level, const core::work::WorkPermit& permit,
                                 const boost::cobalt::executor& executor)
        : ArchiveStream(
              std::vector<ArchiveInput>{
                  {.source_ = source, .entry_name_ = {}},
    },
              profile, level, permit, executor)
    {
    }

    ArchiveStream::ArchiveStream(std::vector<ArchiveInput> inputs, const ArchiveProfile& profile,
                                 int level, const core::work::WorkPermit& permit,
                                 const boost::cobalt::executor& executor,
                                 ExtractionProgress progress, TarBlockSize tar_block_size)
        : input_(executor)
    {
        asio::writable_pipe output(executor);
        asio::connect_pipe(input_, output);
        std::promise<void> completion;
        completion_ = completion.get_future();
        permit.startProducer(
            [sources = std::move(inputs), profile, pipe = std::move(output),
             done = std::move(completion), level, tar_block_size,
             updates = std::move(progress)]() mutable -> void
            {
                try
                {
                    auto sink = [&](std::span<const char> bytes)
                    {
                        if (updates.encoded_)
                            updates.encoded_(bytes);
                        // Avoid Asio's default 64 KiB limit per pipe write.
                        asio::write(pipe, asio::buffer(bytes.data(), bytes.size()),
                                    [total = bytes.size()](const boost::system::error_code& error,
                                                           std::size_t written)
                                    { return error ? 0 : total - written; });
                    };
                    writeArchive(sources, profile, level, sink, updates, tar_block_size);
                    done.set_value();
                }
                catch (...)
                {
                    done.set_exception(std::current_exception());
                    // Preserve the reader's exception and classify the producer as failed.
                    throw;
                }
                boost::system::error_code ignored;
                pipe.close(ignored);
            });
    }

    void ArchiveStream::cancel() noexcept
    {
        boost::system::error_code ignored;
        input_.close(ignored);
    }

    auto ArchiveStream::read(std::span<char> output) -> boost::cobalt::task<std::size_t>
    {
        auto [error, size] = co_await input_.async_read_some(
            asio::buffer(output.data(), output.size()), asio::as_tuple(boost::cobalt::use_op));
        if (error == asio::error::eof || error == asio::error::broken_pipe)
        {
            completion_.get();
            co_return 0;
        }
        if (error)
        {
            throw boost::system::system_error(error);
        }
        co_return size;
    }
} // namespace netdisk::utils::compression
