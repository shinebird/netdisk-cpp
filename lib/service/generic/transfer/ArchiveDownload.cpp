#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReader.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <map>

#include <boost/asio/post.hpp>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace compression = utils::compression;
    auto archiveNameLess(const std::filesystem::path& left, const std::filesystem::path& right)
        -> bool
    {
#ifdef _WIN32
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
        return left < right;
#endif
    }

    namespace
    {
        auto batchInputs(const std::vector<fs::path>& paths, bool strict, std::stop_token stop)
            -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
        {
            std::vector<compression::ArchiveInput> inputs;
            std::map<fs::path, fs::path, decltype(&archiveNameLess)> names(&archiveNameLess);
            for (const auto& path : paths)
            {
                if (stop.stop_requested())
                    throw core::work::WorkException(core::work::WorkError::cancelled);
                std::error_code error;
                auto source = fs::canonical(path, error);
                if (error == std::errc::no_such_file_or_directory ||
                    error == std::errc::not_a_directory)
                {
                    if (strict)
                        return std::unexpected(ArchiveError::missing);
                    continue;
                }
                if (error == std::errc::permission_denied)
                {
                    return std::unexpected(ArchiveError::denied);
                }
                if (error)
                {
                    throw fs::filesystem_error("Unable to access batch download path", path, error);
                }
                if (utils::filesystem::reservedUploadPath(source))
                    return std::unexpected(ArchiveError::denied);
                const auto status = fs::status(source);
                if (!fs::is_regular_file(status) && !fs::is_directory(status))
                {
                    return std::unexpected(ArchiveError::invalid);
                }
                const auto normalized = path.lexically_normal();
                auto name = normalized.has_filename() ? normalized.filename()
                                                      : normalized.parent_path().filename();
                if (name.empty() || name == "." || name == "..")
                {
                    name = source.has_filename() ? source.filename() : fs::path("root");
                }
                const auto [position, inserted] = names.try_emplace(name, source);
                if (inserted)
                {
                    inputs.push_back(
                        {.source_ = std::move(source), .entry_name_ = std::move(name)});
                    continue;
                }
                const auto& previous = position->second;
                if (previous != source &&
                    (archiveNameLess(source, previous) || archiveNameLess(previous, source) ||
                     !fs::equivalent(previous, source)))
                {
                    return std::unexpected(ArchiveError::conflict);
                }
            }
            return inputs;
        }

    } // namespace
    auto legacyArchiveInputs(const std::vector<fs::path>& paths, std::stop_token stop)
        -> std::expected<std::vector<compression::ArchiveInput>, ArchiveError>
    {
        return batchInputs(paths, false, stop);
    }

    auto ArchivePlan::blockSize() const -> compression::TarBlockSize
    {
        return profile_->method_ == "tar" ? compression::TarBlockSize::medium
                                          : compression::TarBlockSize::regular;
    }

    auto selectArchive(const ArchiveRequest& request) -> std::expected<ArchivePlan, ArchiveError>
    {
        if (request.paths_.empty())
            return std::unexpected(ArchiveError::invalid);
        const auto* profile = compression::findProfile(
            request.method_.empty() ? std::string_view("zip") : std::string_view(request.method_),
            request.codec_);
        if (!profile)
            return std::unexpected(ArchiveError::invalid);
        const auto level = request.level_.value_or(profile->default_level_);
        if (level < profile->min_level_ || level > profile->max_level_)
            return std::unexpected(ArchiveError::invalid);
        return ArchivePlan{{}, profile, level};
    }

    auto prepareArchive(const ArchiveRequest& request, std::stop_token stop)
        -> std::expected<ArchivePlan, ArchiveError>
    {
        auto plan = selectArchive(request);
        if (!plan)
            return plan;
        try
        {
            std::vector<fs::path> paths;
            paths.reserve(request.paths_.size());
            for (const auto& value : request.paths_)
            {
                const auto& path = paths.emplace_back(localPath(value));
                if (!path.is_absolute())
                    return std::unexpected(ArchiveError::invalid);
            }
            auto inputs = batchInputs(paths, true, stop);
            if (!inputs)
                return std::unexpected(inputs.error());
            plan->inputs_ = std::move(*inputs);
            return plan;
        }
        catch (const std::invalid_argument&)
        {
            return std::unexpected(ArchiveError::invalid);
        }
        catch (const std::system_error& e)
        {
            auto ec = e.code();
            if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory)
                return std::unexpected(ArchiveError::missing);
            if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
                return std::unexpected(ArchiveError::denied);
            if (ec == std::errc::invalid_argument || ec == std::errc::illegal_byte_sequence ||
                ec == std::errc::filename_too_long)
                return std::unexpected(ArchiveError::invalid);
            return std::unexpected(ArchiveError::failed);
        }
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
