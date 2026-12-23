#pragma once

#include "netdisk-cpp/service/generic/files/FileQuery.hpp"

#include <array>
#include <chrono>
#include <mutex>

namespace netdisk::service::files
{
    inline constexpr std::uint32_t max_results = 10000;
    inline constexpr std::uint32_t max_depth = 64;
    inline constexpr std::uint64_t max_scanned = 1000000;

    enum class SearchType : std::uint8_t
    {
        all,
        file,
        directory,
        symlink,
        hardlinked
    };
    enum class SearchEnd : std::uint8_t
    {
        completed,
        result_limit,
        scan_limit,
        depth_limit
    };
    struct SearchOptions
    {
            std::string path_, name_;
            SearchType type_ = SearchType::all;
            bool recursive_{}, case_sensitive_{};
            std::uint32_t limit_ = 1000, max_depth_ = 32;
            bool inspect_links_{};
    };
    struct SearchProgress
    {
            std::uint64_t scanned_{}, matched_{}, skipped_{};
            std::optional<SearchEnd> end_;
    };
    struct SearchBatch
    {
            std::vector<FileInfo> files_;
            SearchProgress progress_;
            bool notify_{};
    };

    void validateSearch(const SearchOptions& options);
    auto searchReason(SearchEnd end) -> std::string_view;
    auto searchType(SearchType type) -> std::string_view;
    void checkProgress(const SearchProgress& progress, const SearchProgress& previous,
                       std::uint64_t received, std::uint32_t limit);

    class SearchBudget
    {
            friend class SearchPermit;
            std::mutex mutex_;
            std::array<std::optional<std::int64_t>, 8> owners_{};
    };

    class SearchPermit
    {
        public:
            SearchPermit(SearchBudget& budget, std::int64_t owner);
            ~SearchPermit();
            SearchPermit(const SearchPermit&) = delete;
            auto operator=(const SearchPermit&) -> SearchPermit& = delete;

        private:
            SearchBudget& budget_;
            std::size_t slot_{};
    };

    // One cursor per request. Open and advance on a file worker only.
    class FileSearch
    {
        public:
            explicit FileSearch(SearchOptions options);
            FileSearch(const FileSearch&) = delete;
            auto operator=(const FileSearch&) -> FileSearch& = delete;
            auto next(std::stop_token stop) -> SearchBatch;

        private:
            SearchOptions options_;
            SearchProgress progress_;
            struct Cursor
            {
                    std::filesystem::directory_iterator it_;
                    std::unique_ptr<utils::filesystem::LinkDirectory> links_;
                    std::filesystem::path path_;
                    Cursor(const std::filesystem::path& root, bool inspect);
                    void advance();
            };
            std::vector<Cursor> stack_;
            std::chrono::steady_clock::time_point last_;
            bool depth_limited_{};
    };
} // namespace netdisk::service::files
