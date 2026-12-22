#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/data/ShareableFile.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <algorithm>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <boost/locale/utf.hpp>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::service::files
{
    namespace fs = std::filesystem;
    namespace work = core::work;
    namespace
    {
        auto validText(std::string_view text) -> bool
        {
            using namespace boost::locale::utf;
            auto it = text.begin();
            while (it != text.end())
                if (!is_valid_codepoint(utf_traits<char>::decode(it, text.end())))
                    return false;
            return !text.contains('\0');
        }

        auto fold(char c) -> char
        {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
        }

        auto matches(std::string_view name, const SearchOptions& options) -> bool
        {
            if (options.case_sensitive_)
                return name.contains(options.name_);
            return std::ranges::search(name, options.name_, std::ranges::equal_to{}, fold, fold)
                       .begin() != name.end();
        }

        auto text(const fs::path& path) -> std::string
        {
            const auto raw = path.generic_u8string();
            return {raw.begin(), raw.end()};
        }

        auto kind(const fs::path& path) -> std::optional<SearchType>
        {
#ifdef _WIN32
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES ||
                (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)))
                return {};
            return attributes & FILE_ATTRIBUTE_DIRECTORY ? SearchType::directory : SearchType::file;
#else
            const auto status = fs::symlink_status(path);
            if (fs::is_directory(status))
                return SearchType::directory;
            if (fs::is_regular_file(status))
                return SearchType::file;
            return {};
#endif
        }
    } // namespace

    auto searchReason(SearchEnd end) -> std::string_view
    {
        switch (end)
        {
        case SearchEnd::completed:
            return "COMPLETED";
        case SearchEnd::result_limit:
            return "RESULT_LIMIT";
        case SearchEnd::scan_limit:
            return "SCAN_LIMIT";
        case SearchEnd::depth_limit:
            return "DEPTH_LIMIT";
        }
        throw std::invalid_argument("Invalid search reason");
    }
    auto searchType(SearchType type) -> std::string_view
    {
        switch (type)
        {
        case SearchType::all:
            return "all";
        case SearchType::file:
            return "file";
        case SearchType::directory:
            return "directory";
        }
        throw std::invalid_argument("Invalid search type");
    }

    void validateSearch(const SearchOptions& options)
    {
        if (options.path_.empty() || options.path_ == "root" || !validText(options.path_) ||
            options.name_.empty() || options.name_.size() > 256 || !validText(options.name_) ||
            !options.limit_ || options.limit_ > max_results || !options.max_depth_ ||
            options.max_depth_ > max_depth)
            throw std::invalid_argument("Invalid search parameters");
        (void)searchType(options.type_);
    }

    void checkProgress(const SearchProgress& progress, const SearchProgress& previous,
                       std::uint64_t received, std::uint32_t limit)
    {
        if (previous.end_ || progress.scanned_ < previous.scanned_ ||
            progress.scanned_ > max_scanned || progress.matched_ != received || received > limit ||
            received > progress.scanned_ || progress.skipped_ < previous.skipped_ ||
            progress.skipped_ > progress.scanned_ ||
            (progress.end_ == SearchEnd::result_limit && received != limit) ||
            (progress.end_ == SearchEnd::scan_limit && progress.scanned_ != max_scanned))
            throw std::runtime_error("Invalid search progress");
    }

    SearchPermit::SearchPermit(SearchBudget& budget, std::int64_t owner) : budget_(budget)
    {
        std::lock_guard lock(budget.mutex_);
        auto& slots = budget.owners_;
        const auto it = std::ranges::find(slots, std::optional<std::int64_t>{});
        if (it == slots.end() || std::ranges::count(slots, std::optional(owner)) >= 2)
            throw work::WorkException(work::WorkError::busy);
        slot_ = static_cast<std::size_t>(it - slots.begin());
        *it = owner;
    }

    SearchPermit::~SearchPermit()
    {
        std::lock_guard lock(budget_.mutex_);
        budget_.owners_[slot_].reset();
    }

    FileSearch::FileSearch(SearchOptions options)
        : options_(std::move(options)), last_(std::chrono::steady_clock::now())
    {
        validateSearch(options_);
        auto root = absolutePath(options_.path_);
        transfer::checkBatchPath(root);
        if (!fs::is_directory(checkedStatus(root)))
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
        stack_.emplace_back(root);
    }

    auto FileSearch::next(std::stop_token stop) -> SearchBatch
    {
        SearchBatch batch;
        // Allow for escaped UTF-8 and both protocols' framing. Check actual sizes in the adapters.
        std::size_t budget = max_bytes - 512;
        for (unsigned inspected = 0; inspected < 512 && batch.files_.size() < max_files;
             ++inspected)
        {
            if (stop.stop_requested())
                throw work::WorkException(work::WorkError::cancelled);
            while (!stack_.empty() && stack_.back() == fs::directory_iterator{})
                stack_.pop_back();
            if (stack_.empty() || progress_.matched_ == options_.limit_ ||
                progress_.scanned_ == max_scanned)
                break;
            const auto entry = *stack_.back();
            const auto& path = entry.path();
            // Each native code unit takes at most six bytes even as a JSON escape.
            const auto cost = 256 + 6 * (path.native().size() + path.filename().native().size());
            if (cost > budget && !batch.files_.empty())
                break;
            std::error_code ec;
            stack_.back().increment(ec);
            if (ec)
                throw std::system_error(ec);
            ++progress_.scanned_;
            try
            {
                const auto type = kind(path);
                if (!type || utils::filesystem::reservedUploadPath(path))
                {
                    ++progress_.skipped_;
                    continue;
                }
                const auto name = text(path.filename());
                if (!validText(name))
                {
                    ++progress_.skipped_;
                    continue;
                }
                const bool dir = *type == SearchType::directory;
                if ((options_.type_ == SearchType::all || options_.type_ == *type) &&
                    matches(name, options_))
                {
                    const data::ShareableFile info(entry);
                    batch.files_.push_back(
                        {name, text(path), info.file_size_, info.last_modified_, dir});
                    ++progress_.matched_;
                    budget -= std::min(budget, cost);
                }
                if (options_.recursive_ && dir)
                {
                    if (stack_.size() >= options_.max_depth_)
                        depth_limited_ = true;
                    else
                    {
                        if (kind(path) != SearchType::directory)
                        {
                            ++progress_.skipped_;
                            continue;
                        }
                        stack_.emplace_back(path);
                    }
                }
            }
            catch (const std::system_error& error)
            {
                const auto code = error.code();
                if (code != std::errc::permission_denied &&
                    code != std::errc::operation_not_permitted &&
                    code != std::errc::no_such_file_or_directory &&
                    code != std::errc::not_a_directory && code != std::errc::illegal_byte_sequence)
                    throw;
                ++progress_.skipped_;
            }
        }
        while (!stack_.empty() && stack_.back() == fs::directory_iterator{})
            stack_.pop_back();
        if (stack_.empty())
            progress_.end_ = depth_limited_ ? SearchEnd::depth_limit : SearchEnd::completed;
        else if (progress_.matched_ == options_.limit_)
            progress_.end_ = SearchEnd::result_limit;
        else if (progress_.scanned_ == max_scanned)
            progress_.end_ = SearchEnd::scan_limit;
        batch.progress_ = progress_;
        const auto now = std::chrono::steady_clock::now();
        batch.notify_ = progress_.end_ || now - last_ >= std::chrono::milliseconds(500);
        if (batch.notify_)
            last_ = now;
        return batch;
    }
} // namespace netdisk::service::files
