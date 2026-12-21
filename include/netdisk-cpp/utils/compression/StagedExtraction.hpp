#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>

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

    // Blocking, owned exclusively by the archive worker. A failed or abandoned
    // transaction discards only unpublished files belonging to this instance.
    class StagedExtraction
    {
            struct State;
            std::unique_ptr<State> state_;

        public:
            StagedExtraction(const std::filesystem::path& root, bool confirmed,
                             const std::filesystem::path& protected_directory = {});
            ~StagedExtraction();
            void directory(const std::filesystem::path& relative);
            auto open(const std::filesystem::path& relative)
                -> std::unique_ptr<std::FILE, decltype(&std::fclose)>;
            void account(std::size_t count);
            void finish(std::FILE* file, std::optional<std::int64_t> modified);
            void publish(const std::function<void()>& check);
            auto files() const -> std::uint64_t;
            auto directories() const -> std::uint64_t;
            auto bytes() const -> std::uint64_t;
            auto published() const -> std::uint64_t;
    };
} // namespace netdisk::utils::compression
