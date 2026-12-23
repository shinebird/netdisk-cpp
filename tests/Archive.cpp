#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;
namespace compression = netdisk::utils::compression;

namespace
{
    auto bytes(const fs::path& path) -> std::vector<char>
    {
        std::ifstream input(path, std::ios::binary);
        if (!input)
        {
            throw std::runtime_error("Missing extracted file");
        }
        return {std::istreambuf_iterator<char>(input), {}};
    }

    void verify(const fs::path& destination, const fs::path& name,
                const std::vector<char>& expected)
    {
        if (bytes(destination / name) != expected ||
            (fs::file_size(destination / "empty.bin") != 0u) ||
            !fs::is_directory(destination / "empty-dir"))
        {
            throw std::runtime_error("Extracted tree differs");
        }
    }

    auto sourceFor(const std::vector<char>& buffer) -> compression::ArchiveSource
    {
        return
            [&buffer, offset = std::size_t{}](std::span<char> block) mutable -> unsigned long long
        {
            const auto count = std::min({block.size(), buffer.size() - offset, std::size_t{193}});
            std::copy_n(buffer.data() + offset, count, block.data());
            offset += count;
            return count;
        };
    }

    void checkSkipped(const fs::path& dest)
    {
        using Policy = compression::ArchiveConflictPolicy;
        fs::create_directories(dest);
        std::ofstream(dest / "old") << "keep";
        for (const bool replace : {false, true})
        {
            compression::StagedExtraction stage(dest, Policy::skip);
            auto item = stage.open("old");
            if (item.action_ != compression::StagedExtraction::EntryAction::skip || item.file_ ||
                std::distance(fs::directory_iterator(dest), fs::directory_iterator()) != 1)
                throw std::runtime_error("Skipped file unexpectedly staged");
            stage.account(377);
            auto created = stage.open("new");
            stage.finish(created.file_.get(), {});
            created.file_.reset();
            fs::rename(dest / "old", dest / "original");
            if (replace)
                std::ofstream(dest / "old") << "new";
            try
            {
                stage.publish([] {});
                throw std::runtime_error("Skipped target was removed or replaced");
            }
            catch (const std::system_error&)
            {
                if (stage.published() || fs::exists(dest / "new"))
                    throw std::runtime_error("Published before validating skipped entries");
            }
            if (replace)
                fs::remove(dest / "old");
            fs::rename(dest / "original", dest / "old");
        }
        compression::StagedExtraction stage(dest, Policy::skip);
        stage.open("old");
        stage.account(1ULL << 40);
        try
        {
            stage.account(1);
            throw std::runtime_error("Skipped bytes bypassed the archive limit");
        }
        catch (const compression::ArchiveLimit&)
        {
        }
    }

    void checkComparisonIO(const fs::path& root)
    {
        using Stage = compression::StagedExtraction;
        using enum compression::ArchiveConflictPolicy;
        // Same size even for changed files. The final byte forces a verified prefix copy.
        const std::string body(65536 + 377, 'a');
        for (unsigned same : {0u, 1u, 5u, 9u, 10u})
        {
            const auto folder = root / std::to_string(same);
            fs::create_directories(folder);
            Stage stage(folder, overwrite_if_different);
            for (unsigned i = 0; i < 10; ++i)
            {
                auto prior = body;
                if (i >= same)
                    prior.back() = 'b';
                const auto name = std::to_string(i);
                std::ofstream(folder / name, std::ios::binary) << prior;
                auto entry = stage.open(name, body.size());
                stage.consume(entry, body, {});
                stage.complete(entry, {});
                if (entry.file_)
                {
                    stage.finish(entry.file_.get(), {});
                    entry.file_.reset();
                }
            }
            std::uint64_t count{}, staged{};
            for (const auto& item : fs::directory_iterator(folder))
                if (item.path().extension() == ".part")
                {
                    ++count;
                    staged += item.file_size();
                }
            const auto stats = stage.skipped().value();
            if (stage.compared() != body.size() * 10 || count != 10 - same ||
                staged != body.size() * count || stats.files_ != same ||
                stats.replaced_.bytes_ != staged || !stats.valid(10, body.size() * 10))
                throw std::runtime_error("Unexpected staged comparison bytes");
            stage.publish([] {});
            for (unsigned i = 0; i < 10; ++i)
                if (bytes(folder / std::to_string(i)) !=
                    std::vector<char>(body.begin(), body.end()))
                    throw std::runtime_error("Invalid copied prefix");
            std::cout << "Same " << same * 10 << "%, compared " << stage.compared() << ", staged "
                      << staged << '\n';
        }
    }

    void checkComparison(const fs::path& root)
    {
        using Stage = compression::StagedExtraction;
        using enum compression::ArchiveConflictPolicy;
        fs::create_directories(root);
        const auto dest = root / "data";
        const std::string prefix(2 * 65536 + 377, 'a');
        const auto run =
            [&](const std::string& old, const std::string& fresh, bool known, bool change)
        {
            std::ofstream(dest, std::ios::binary) << old;
            Stage stage(root, overwrite_if_different);
            auto item = stage.open("data", known ? std::optional(fresh.size()) : std::nullopt);
            const auto n = std::min(prefix.size(), fresh.size());
            stage.consume(item, {fresh.data(), n}, {});
            if (change)
                std::ofstream(dest, std::ios::binary) << "changed";
            if (n < fresh.size())
                stage.consume(item, {fresh.data() + n, fresh.size() - n}, {});
            stage.complete(item, {});
            if (item.file_)
                stage.finish(item.file_.get(), {});
            item.file_.reset();
            stage.publish([] {});
            const auto stats = stage.skipped().value();
            if (!stats.valid(1, fresh.size()) || stats.files_ != (fresh == old) ||
                stage.published() != (fresh != old) ||
                (known && old.size() != fresh.size() && stage.compared()) ||
                bytes(dest) != std::vector<char>(fresh.begin(), fresh.end()))
                throw std::runtime_error("Incorrect comparison result");
        };
        for (bool known : {false, true})
        {
            run("", "", known, false);
            run("", "more", known, false);
            run("prior", "", known, false);
            run(prefix, prefix, known, false);
            run(prefix + "a", prefix + "b", known, false);
            run(prefix + "a", prefix, known, false);
            run(prefix, prefix + "a", known, false);
        }
        try
        {
            run(prefix + "a", prefix + "b", false, true);
            throw std::runtime_error("Unstable prefix accepted");
        }
        catch (const compression::ComparisonFailure&)
        {
        }
        if (fs::file_size(dest) != 7)
            throw std::runtime_error("Concurrent change overwritten");
        std::ofstream(dest, std::ios::binary) << prefix;
        for (auto policy : {skip_identical, overwrite_if_different})
        {
            Stage stage(root, policy);
            auto entry = stage.open("data", prefix.size());
            stage.consume(entry, prefix, {});
            stage.complete(entry, {});
            fs::rename(dest, root / "original");
            std::ofstream(dest, std::ios::binary) << prefix;
            try
            {
                stage.publish([] {});
                throw std::runtime_error("Target replacement went unnoticed");
            }
            catch (const compression::ComparisonFailure& e)
            {
                if (std::string_view(e.what()) != "DESTINATION_CHANGED")
                    throw;
            }
            fs::remove(root / "original");
        }
        Stage cancelled(root, overwrite_if_different);
        auto item = cancelled.open("data");
        cancelled.consume(item, prefix, {});
        std::stop_source stop;
        stop.request_stop();
        try
        {
            cancelled.consume(item, {"x", 1}, stop.get_token());
        }
        catch (const std::runtime_error&)
        {
            return;
        }
        throw std::runtime_error("Comparison ignored cancellation");
    }

    void checkLinks(const fs::path& root)
    {
        const auto source = root / "link-src";
        fs::create_directories(source);
        const auto body = source / fs::path(u8"链接.bin");
        std::ofstream(body, std::ios::binary) << "body";
        std::error_code ec;
        fs::create_hard_link(body, source / "hard", ec);
        if (ec)
        {
            std::cout << "Hard links unavailable: " << ec.message() << '\n';
            return;
        }
        fs::create_symlink(body.filename(), source / "symbolic", ec);
        const bool symbolic = !ec;
        const compression::ArchiveInput entry{source, "tools"};
        const auto inputs = compression::planLinkedArchive(std::span(&entry, 1), {});
        const auto& profile = *compression::findProfile("tar", {});
        std::vector<char> content;
        compression::writeArchive(inputs, profile, profile.default_level_,
                                  [&](std::span<const char> block)
                                  { content.insert(content.end(), block.begin(), block.end()); });
        const auto dest = root / "restored";
        compression::StagedExtraction stage(dest, compression::ArchiveConflictPolicy::error, {},
                                            compression::ArchiveLinks::strict);
        compression::extractArchive(sourceFor(content), dest, "tar", {}, {.stage_ = &stage});
        const auto stats = stage.prepareLinks([] {});
        const auto first = dest / "tools" / body.filename();
        if (stage.files() != 1 || stage.bytes() != 4 || stats.hard_ != 1 ||
            stats.symbolic_ != symbolic || fs::exists(first))
            throw std::runtime_error("Incorrect archive link staging");
        stage.publish([] {});
        if (!fs::equivalent(first, dest / "tools/hard") || bytes(first) != bytes(body) ||
            (symbolic && fs::read_symlink(dest / "tools/symbolic") != body.filename()))
            throw std::runtime_error("Link relationship lost");
        // Abort after publishing a link. A partial receipt counts only entries with a body.
        const auto partial = root / "partial";
        {
            compression::StagedExtraction interrupted(partial,
                                                      compression::ArchiveConflictPolicy::error, {},
                                                      compression::ArchiveLinks::strict);
            auto file = interrupted.open("body");
            file.file_.reset();
            interrupted.link("one", "body", false);
            interrupted.link("two", "body", false);
            interrupted.prepareLinks([] {});
            struct Stop
            {
            };
            try
            {
                interrupted.publish(
                    [&]
                    {
                        if (fs::exists(partial / "one"))
                            throw Stop{};
                    });
                throw std::runtime_error("Expected partial archive publication");
            }
            catch (const Stop&)
            {
                if (interrupted.published() != 1)
                    throw std::runtime_error("Partial receipt included aliases");
            }
        }
        if (std::distance(fs::directory_iterator(partial), fs::directory_iterator()) != 2 ||
            !fs::equivalent(partial / "one", partial / "body"))
            throw std::runtime_error("Incorrect cleanup after partial publication");
        std::ofstream(body, std::ios::binary) << "changed";
        try
        {
            compression::writeArchive(inputs, profile, profile.default_level_,
                                      [](std::span<const char>) {});
        }
        catch (const std::exception&)
        {
            return;
        }
        throw std::runtime_error("Stale linked source accepted");
    }
} // namespace

auto main() -> int
{
    try
    {
        compression::TemporaryDirectory temporary(fs::temp_directory_path());
        checkComparisonIO(temporary.location() / "comparison-io");
        checkComparison(temporary.location() / "compare");
        checkSkipped(temporary.location() / "skip");
        checkLinks(temporary.location());
        auto source = temporary.location() / "source";
        fs::create_directories(source / "empty-dir");
        fs::create_directories(source / "sub");
        fs::path name = fs::path(u8"sub/下载 +%.bin");
        std::vector<char> expected(170'011);
        std::mt19937 engine(17);
        for (auto& value : expected)
        {
            value = static_cast<char>(engine());
        }
        std::ofstream(source / name, std::ios::binary).write(expected.data(), expected.size());
        std::ofstream(source / "empty.bin", std::ios::binary).close();
        const auto& zip = compression::archiveProfiles().front();
        auto rejected = [&](const compression::ArchiveInput& input)
        {
            try
            {
                compression::writeArchive(std::span(&input, 1), zip, zip.default_level_,
                                          [](std::span<const char>) {});
            }
            catch (const std::exception&)
            {
                return;
            }
            throw std::runtime_error("Unsafe or stale archive input accepted");
        };
        const auto changed = temporary.location() / "changed";
        std::ofstream(changed) << "first";
        compression::ArchiveInput selected{changed, "folder/file",
                                           compression::ArchiveLayout::relative,
                                           compression::archiveSourceVersion(changed)};
        rejected({changed, "folder/file"});
        for (const auto* bad : {"", "../escape", "folder/../file", "folder/./file", "/file", "a:b"})
        {
            auto input = selected;
            input.entry_name_ = bad;
            rejected(input);
        }
        std::ofstream(changed) << "replacement";
        rejected(selected);
        fs::remove(changed);
        rejected(selected);
        int index = 0;
        for (const auto& profile : compression::archiveProfiles())
        {
            std::cout << profile.method_ << "/" << profile.codec_ << std::endl;
            const auto path =
                temporary.location() / (std::to_string(++index) + std::string(profile.extension_));
            std::ofstream output(path, std::ios::binary);
            output.exceptions(std::ios::badbit | std::ios::failbit);
            compression::writeArchive(source, profile, profile.default_level_,
                                      [&](std::span<const char> data) -> void
                                      { output.write(data.data(), data.size()); });
            output.close();
            auto contents = bytes(path);
            auto dest = temporary.location() / (std::to_string(index) + "-stream");
            unsigned files_started{};
            compression::extractArchive(sourceFor(contents), dest, {}, [&] { ++files_started; });
            if (files_started != 2)
            {
                throw std::runtime_error(
                    "Expected one receipt per regular file, including empty files");
            }
            verify(dest, name, expected);
            std::ofstream(dest / "unrelated.txt") << "keep";
            std::ofstream(dest / name, std::ios::binary) << "replace";
            {
                compression::StagedExtraction stage(dest, compression::ArchiveConflictPolicy::skip);
                compression::extractArchive(sourceFor(contents), dest, profile.method_, {},
                                            {.stage_ = &stage});
                stage.publish([] {});
                if (stage.skipped() != compression::ArchiveSkipStats{2, expected.size()} ||
                    stage.bytes() != expected.size() || stage.files() != 2 || stage.published() ||
                    fs::file_size(dest / name) != 7)
                    throw std::runtime_error("Incorrect all-skipped archive");
            }
            {
                using enum compression::ArchiveConflictPolicy;
                for (const auto policy : {overwrite_if_different, skip_identical})
                {
                    compression::StagedExtraction stage(dest, policy);
                    compression::extractArchive(sourceFor(contents), dest, profile.method_, {},
                                                {.stage_ = &stage});
                    stage.publish([] {});
                    const auto counts = stage.skipped().value();
                    if (!counts.valid(2, expected.size()) || counts.policy_ != policy ||
                        counts.replaced_.files_ != (policy == overwrite_if_different))
                        throw std::runtime_error("Invalid replacement stats");
                    verify(dest, name, expected);
                }
            }
            compression::extractArchive(path, dest, profile.method_);
            verify(dest, name, expected);
            if (bytes(dest / "unrelated.txt") != std::vector<char>{'k', 'e', 'e', 'p'})
            {
                throw std::runtime_error("Unrelated file changed during extraction");
            }
            dest = temporary.location() / (std::to_string(index) + "-file");
            compression::extractArchive(path, dest);
            verify(dest, name, expected);
            const std::array inputs = {
                compression::ArchiveInput{       .source_ = source,    .entry_name_ = "source"},
                compression::ArchiveInput{.source_ = source / name, .entry_name_ = "other.bin"},
            };
            std::vector<char> batch;
            const auto append = [&batch](std::span<const char> data) -> void
            { batch.append_range(data); };
            compression::writeArchive(inputs, profile, profile.default_level_, append);
            dest = temporary.location() / (std::to_string(index) + "-batch");
            compression::extractArchive(sourceFor(batch), dest, profile.method_);
            verify(dest / "source", name, expected);
            if (bytes(dest / "other.bin") != expected || fs::exists(dest / name))
            {
                throw std::runtime_error("Batch archive lost its top-level layout");
            }
            batch.clear();
            compression::writeArchive(std::span<const compression::ArchiveInput>{}, profile,
                                      profile.default_level_, append);
            dest = temporary.location() / (std::to_string(index) + "-empty");
            compression::extractArchive(sourceFor(batch), dest, profile.method_);
            if (!fs::is_empty(dest))
            {
                throw std::runtime_error("Expected an empty batch archive");
            }
            contents.resize(contents.size() / 3);
            auto incomplete = temporary.location() / (std::to_string(index) + "-incomplete");
            bool rejected = false;
            try
            {
                compression::extractArchive(sourceFor(contents), incomplete);
            }
            catch (const std::exception&)
            {
                rejected = true;
            }
            if (!rejected)
            {
                throw std::runtime_error("Truncated archive was accepted");
            }
        }
        if (index != 23)
        {
            throw std::runtime_error("Incomplete profile coverage");
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
