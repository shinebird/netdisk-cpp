#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace netdisk::utils::delta
{
    struct DeltaPlan;
}
namespace netdisk::utils::compression
{
    struct ArchiveProfile
    {
            std::string_view method_;
            std::string_view codec_;
            std::string_view extension_;
            int min_level_;
            int max_level_;
            int default_level_;
    };

    enum class TarBlockSize : int
    {
        regular = 64 * 1024,
        medium = 256 * 1024,
        large = 1024 * 1024,
    };

    using ArchiveSink = std::function<void(std::span<const char>)>;
    // A blocking pull callback on the archive worker. Zero signals a clean EOF.
    using ArchiveSource = std::function<std::size_t(std::span<char>)>;
    using FileStarted = std::function<void()>;

    class StagedExtraction;
    struct ExtractionProgress
    {
            std::stop_token stop_;
            // Called on the archive worker before opening each regular file and after each write.
            std::function<void(const std::filesystem::path&, std::int64_t, std::uint64_t)> update_;
            // Optional archive upload hooks, invoked on the archive worker.
            std::function<void()> directory_;
            std::function<void(std::span<const char>)> encoded_;
            StagedExtraction* stage_{};
            // The reader reports the detected container and outer compression after probing.
            std::function<void(std::string_view, std::string_view)> detected_;
            std::function<void()> completed_;
            std::function<void(bool)> link_;
            std::function<void(const std::filesystem::path&, bool, std::int64_t)> entry_;
            std::function<void(std::string_view)> payload_;
            std::function<const delta::DeltaPlan*()> delta_;
    };

    enum class ArchiveLayout : std::uint8_t
    {
        top_level,
        relative
    };

    enum class ArchiveMember : std::uint8_t
    {
        original,
        regular,
        directory,
        symbolic,
        hard
    };
    struct ArchiveInput
    {
            std::filesystem::path source_;
            // An empty name expands a directory's contents at the archive root.
            std::filesystem::path entry_name_;
            ArchiveLayout layout_ = ArchiveLayout::top_level;
            std::string version_;
            ArchiveMember member_{};
            std::filesystem::path target_;
            std::uint64_t linked_size_{};
            bool incremental_{}, omit_{};
            std::shared_ptr<const delta::DeltaPlan> delta_;
    };

    using ArchivePlanningObserver = std::function<void(bool, std::size_t)>;
    auto planLinkedArchive(std::span<const ArchiveInput> roots, std::stop_token stop,
                           const ArchivePlanningObserver& observer = {})
        -> std::vector<ArchiveInput>;
    auto archiveSourceVersion(const std::filesystem::path& source) -> std::string;
    auto archiveTemporaryRoot() -> const std::filesystem::path&;
    auto archiveProfiles() -> std::span<const ArchiveProfile>;
    auto findProfile(std::string_view method, std::string_view codec) -> const ArchiveProfile*;
    void writeArchive(const std::filesystem::path& input, const ArchiveProfile& profile, int level,
                      const ArchiveSink& sink);
    void writeArchive(std::span<const ArchiveInput> inputs, const ArchiveProfile& profile,
                      int level, const ArchiveSink& sink, const ExtractionProgress& progress = {},
                      TarBlockSize tar_block_size = TarBlockSize::regular);

    class InvalidArchive : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };

    // Extract directly, replacing regular files in archive order. A failure leaves prior writes.
    void extractArchive(const ArchiveSource& source, const std::filesystem::path& destination,
                        std::string_view method = {}, const FileStarted& file_started = {},
                        const ExtractionProgress& progress = {});
    void extractArchive(const std::filesystem::path& archive,
                        const std::filesystem::path& destination, std::string_view method = {},
                        const FileStarted& file_started = {},
                        const ExtractionProgress& progress = {});

    class TemporaryDirectory
    {
        public:
            explicit TemporaryDirectory(const std::filesystem::path& parent);
            ~TemporaryDirectory();
            TemporaryDirectory(const TemporaryDirectory&) = delete;
            auto operator=(const TemporaryDirectory&) -> TemporaryDirectory& = delete;
            auto location() const -> const std::filesystem::path& { return path_; }

        private:
            std::filesystem::path path_;
    };
} // namespace netdisk::utils::compression
