#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveBuffer.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <array>
#include <exception>

#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    namespace compression = utils::compression;
    namespace cobalt = boost::cobalt;
    namespace asio = boost::asio;

    auto ArchiveReceiver::append(std::uint64_t offset, std::span<const char> data)
        -> cobalt::task<bool>
    {
        if (data.empty() || data.size() > chunk_bytes || offset != received_)
            throw UploadError(Issue::invalid, "Invalid archive chunk");
        if (data.size() > (1ULL << 40) - received_)
            throw UploadError(Issue::limit, "Archive too large");
        if (!co_await input_.write(data))
            co_return false;
        received_ += data.size();
        co_return true;
    }
    namespace
    {
        struct Extraction
        {
                Extraction(const cobalt::executor& ex, std::filesystem::path root,
                           const ArchiveUploadHeader& header, std::stop_token stop)
                    : input_(ex), root_(std::move(root)), header_(header), stop_(stop)
                {
                }
                ArchiveBuffer input_;
                std::filesystem::path root_;
                const ArchiveUploadHeader& header_;
                std::stop_token stop_;
                // Written by the network strand before finishWriting, read after EOF under
                // the buffer mutex. An aborted transport never supplies a valid digest.
                std::string expected_;
                void check() const
                {
                    if (stop_.stop_requested())
                        throw work::WorkException(work::WorkError::cancelled);
                }
                auto unpack() -> ArchiveReceipt
                {
                    check();
                    compression::StagedExtraction stage(root_, header_.confirmed_);
                    utils::Sha256 hash;
                    std::uint64_t bytes{};
                    auto read = [&](std::span<char> output)
                    {
                        check();
                        auto n = input_.read(output);
                        check();
                        if (n)
                        {
                            hash.add({output.data(), n});
                            bytes += n;
                        }
                        return n;
                    };
                    compression::extractArchive(read, root_, header_.method_, {},
                                                {.stop_ = stop_, .stage_ = &stage});
                    // A tar reader can stop before the last padding or even before the
                    // transport commit. Digest every byte and wait for clean EOF.
                    std::array<char, 64 * 1024> rest;
                    while (read(rest))
                    {
                    }
                    check();
                    auto digest = hash.digest();
                    if (expected_ != digest)
                        throw UploadError(Issue::digest, "Archive digest mismatch");
                    try
                    {
                        stage.publish([&] { check(); });
                    }
                    catch (...)
                    {
                        if (stage.published())
                            throw PartialPublication(stage.published());
                        throw;
                    }
                    return {bytes, stage.bytes(), stage.files(), stage.directories(),
                            std::move(digest)};
                }
        };
        auto start(asio::executor_arg_t, cobalt::executor, const work::WorkPermit& permit,
                   Extraction& job) -> cobalt::promise<ArchiveReceipt>
        {
            boost::scope::scope_exit wake([&] { job.input_.finishReading(); });
            auto extract = [&]
            {
                try
                {
                    return job.unpack();
                }
                catch (const compression::InvalidArchive&)
                {
                    throw UploadError(Issue::invalid, "Invalid archive");
                }
                catch (const compression::ExistingFile&)
                {
                    throw UploadError(Issue::exists, "File already exists");
                }
                catch (const compression::ArchiveLimit&)
                {
                    throw UploadError(Issue::limit, "Archive limit exceeded");
                }
                catch (const std::system_error& e)
                {
                    auto code = e.code();
                    if (code == std::errc::not_a_directory || code == std::errc::file_exists ||
                        code == std::errc::too_many_symbolic_link_levels ||
                        code == std::errc::device_or_resource_busy)
                        throw UploadError(Issue::conflict, "Conflicting archive path");
                    throw;
                }
            };
            co_return co_await work::run(permit, extract);
        }
    } // namespace
    auto receiveArchive(work::WorkManager& workers, const ArchiveUploadHeader& header,
                        pro::proxy_view<ArchiveUploadSource> source, std::stop_token stop)
        -> cobalt::task<ArchiveReceipt>
    {
        auto active = workers.trackTransfer();
        auto root = localPath(header.directory_);
        const auto* profile = compression::findProfile(header.method_, header.codec_);
        if (!root.is_absolute() || !profile ||
            (header.level_ &&
             (*header.level_ < profile->min_level_ || *header.level_ > profile->max_level_)))
            throw UploadError(Issue::invalid, "Invalid archive options");
        auto permit = co_await workers.acquire(work::WorkKind::stream_input, stop);
        auto validate = [&]
        {
            for (const auto& part : root.relative_path())
                if (part == ".." || utils::filesystem::reservedUploadPath(part))
                    throw UploadError(Issue::denied, "Reserved destination");
            if (utils::filesystem::reservedUploadPath(root))
                throw UploadError(Issue::denied, "Reserved destination");
        };
        co_await work::run(permit, validate);
        const auto ex = co_await cobalt::this_coro::executor;
        auto buffer = std::make_unique<Extraction>(ex, std::move(root), header, stop);
        auto& job = *buffer;
        std::stop_callback cancel(stop, [&] { job.input_.cancel(); });
        auto extraction = start(asio::executor_arg, ex, permit, job);
        ArchiveReceiver receiver(job.input_);
        std::exception_ptr failure;
        try
        {
            auto digest = co_await source->receive(receiver);
            if (digest.size() == 32)
                job.expected_ = std::move(digest);
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        job.input_.finishWriting();
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        ArchiveReceipt result;
        try
        {
            result = co_await extraction;
        }
        catch (...)
        {
            if (!failure)
                throw;
        }
        if (failure)
            std::rethrow_exception(failure);
        co_return result;
    }
} // namespace netdisk::service::transfer
