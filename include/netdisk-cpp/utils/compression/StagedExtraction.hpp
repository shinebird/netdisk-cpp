#pragma once

#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>

namespace netdisk::utils::compression
{
    class ArchiveLimit : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };
    class ExistingFile : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };

    class ComparisonFailure : public std::runtime_error
    {
        public:
            using std::runtime_error::runtime_error;
    };

    // Blocking, owned exclusively by the archive worker. A failed or abandoned
    // transaction discards only unpublished files belonging to this instance.
    struct ArchiveStage
    {
            std::filesystem::path relative_, stage_;
            std::string identity_, parent_, digest_;
            std::uint64_t size_{};
    };
    auto verifyStage(const std::filesystem::path& root, const ArchiveStage& stage,
                     std::stop_token stop) -> bool;
    void removeStage(const std::filesystem::path& root, const ArchiveStage& stage);

    class StagedExtraction
    {
            struct State;
            std::unique_ptr<State> state_;

        public:
            StagedExtraction(const std::filesystem::path& root, ArchiveConflictPolicy conflict,
                             const std::filesystem::path& protected_directory = {},
                             ArchiveLinks links = ArchiveLinks::off);
            ~StagedExtraction();
            void enableCheckpoints(std::function<void(const ArchiveStage&)> opened);
            auto completedFile() const -> std::optional<ArchiveStage>;
            void retain(std::size_t count) noexcept;
            void restore(const ArchiveStage& stage, std::stop_token stop);
            void directory(const std::filesystem::path& relative);
            void link(const std::filesystem::path& name, const std::filesystem::path& target,
                      bool symbolic);
            auto acceptsLinks() const -> bool;
            auto prepareLinks(const std::function<void()>& check) -> ArchiveLinkStats;
            enum class EntryAction
            {
                write,
                skip,
                compare
            };
            struct ExtractionFile
            {
                    std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, &std::fclose};
                    EntryAction action_{};
            };
            auto open(const std::filesystem::path& relative, std::optional<std::uint64_t> size = {})
                -> ExtractionFile;
            auto reconstruct(const std::filesystem::path&, const delta::DeltaPlan&,
                             const ArchiveSource&, const ExtractionProgress&) -> ExtractionFile;
            void consume(ExtractionFile& entry, std::span<const char> block, std::stop_token stop);
            void complete(ExtractionFile& entry, std::stop_token stop);
            auto compared() const -> std::uint64_t;

        private:
            void promote(ExtractionFile& entry, std::stop_token stop);

        public:
            auto skipped() const -> std::optional<ArchiveSkipStats>;
            void account(std::size_t count);
            void finish(std::FILE* file, std::optional<std::int64_t> modified);
            void publish(const std::function<void()>& check);
            auto files() const -> std::uint64_t;
            auto directories() const -> std::uint64_t;
            auto bytes() const -> std::uint64_t;
            auto published() const -> std::uint64_t;
    };
} // namespace netdisk::utils::compression
