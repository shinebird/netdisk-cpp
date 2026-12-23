#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#include "ExtractionDirectory.hpp"
#include "LinkedSource.hpp"
#include "netdisk-cpp/utils/compression/ArchiveEnumeration.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cwctype>
#include <exception>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <archive.h>
#include <archive_entry.h>

namespace netdisk::utils::compression
{
    namespace fs = std::filesystem;
    namespace
    {
        constexpr ArchiveProfile profiles[] = {
            {     .method_ = "zip",
             .codec_ = "deflate",
             .extension_ = ".zip",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 9},
            {     .method_ = "zip",
             .codec_ = "store",
             .extension_ = ".zip",
             .min_level_ = 0,
             .max_level_ = 0,
             .default_level_ = 0},
            {     .method_ = "zip",
             .codec_ = "bzip2",
             .extension_ = ".zip",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 9},
            {     .method_ = "zip",
             .codec_ = "lzma",
             .extension_ = ".zip",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {     .method_ = "zip",
             .codec_ = "xz",
             .extension_ = ".zip",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {     .method_ = "zip",
             .codec_ = "zstd",
             .extension_ = ".zip",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 4},
            {     .method_ = "tar",
             .codec_ = "",
             .extension_ = ".tar",
             .min_level_ = 0,
             .max_level_ = 0,
             .default_level_ = 0},
            {    .method_ = "gzip",
             .codec_ = "",
             .extension_ = ".tar.gz",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 9},
            {   .method_ = "bzip2",
             .codec_ = "",
             .extension_ = ".tar.bz2",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 9},
            {      .method_ = "xz",
             .codec_ = "",
             .extension_ = ".tar.xz",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 9},
            {    .method_ = "zstd",
             .codec_ = "",
             .extension_ = ".tar.zst",
             .min_level_ = 0,
             .max_level_ = 22,
             .default_level_ = 4},
            {     .method_ = "lz4",
             .codec_ = "",
             .extension_ = ".tar.lz4",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 1},
            {    .method_ = "lzma",
             .codec_ = "",
             .extension_ = ".tar.lzma",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {    .method_ = "lzip",
             .codec_ = "",
             .extension_ = ".tar.lz",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {    .method_ = "lzop",
             .codec_ = "",
             .extension_ = ".tar.lzo",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 5},
            {.method_ = "compress",
             .codec_ = "",
             .extension_ = ".tar.Z",
             .min_level_ = 0,
             .max_level_ = 0,
             .default_level_ = 0},
            {      .method_ = "7z",
             .codec_ = "zstd",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 2},
            {      .method_ = "7z",
             .codec_ = "store",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 0,
             .default_level_ = 0},
            {      .method_ = "7z",
             .codec_ = "deflate",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {      .method_ = "7z",
             .codec_ = "bzip2",
             .extension_ = ".7z",
             .min_level_ = 1,
             .max_level_ = 9,
             .default_level_ = 9},
            {      .method_ = "7z",
             .codec_ = "lzma1",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {      .method_ = "7z",
             .codec_ = "lzma2",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
            {      .method_ = "7z",
             .codec_ = "ppmd",
             .extension_ = ".7z",
             .min_level_ = 0,
             .max_level_ = 9,
             .default_level_ = 6},
        };
        constexpr std::size_t block_size = 64 * 1024;

        // libarchive converts entry names through LC_CTYPE even for wide-path APIs.
        class ArchiveLocale
        {
#ifdef _WIN32
                int previous_mode_ = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
                std::string previous_locale_ = std::setlocale(LC_CTYPE, nullptr);

            public:
                ArchiveLocale()
                {
                    if (std::setlocale(LC_CTYPE, ".UTF-8") == nullptr)
                    {
                        _configthreadlocale(previous_mode_);
                        throw std::runtime_error("Could not select UTF-8 for archive filenames");
                    }
                }
                ~ArchiveLocale()
                {
                    std::setlocale(LC_CTYPE, previous_locale_.c_str());
                    _configthreadlocale(previous_mode_);
                }
#endif
        };

        void check(int result, archive* handle)
        {
            if (result != ARCHIVE_OK)
            {
                const char* reason = archive_error_string(handle);
                throw std::runtime_error((reason != nullptr) ? reason : "archive operation failed");
            }
        }

        struct Output
        {
                const ArchiveSink& sink_;
                std::exception_ptr failure_;
                static auto write(archive* /*unused*/, void* context, const void* bytes,
                                  std::size_t size) noexcept -> la_ssize_t
                {
                    auto& output = *static_cast<Output*>(context);
                    try
                    {
                        if (!output.failure_)
                        {
                            output.sink_({static_cast<const char*>(bytes), size});
                            return static_cast<la_ssize_t>(size);
                        }
                    }
                    catch (...)
                    {
                        output.failure_ = std::current_exception();
                    }
                    return -1;
                }
        };

        void configure(archive* writer, const ArchiveProfile& profile, int level,
                       TarBlockSize tar_block_size)
        {
            if (level < profile.min_level_ || level > profile.max_level_)
            {
                throw std::invalid_argument("Unsupported compression level");
            }
            const auto value = std::to_string(level);
            if (profile.method_ == "zip" || profile.method_ == "7z")
            {
                const bool zip = profile.method_ == "zip";
                check(zip ? archive_write_set_format_zip(writer)
                          : archive_write_set_format_7zip(writer),
                      writer);
                const char* format = zip ? "zip" : "7zip";
                if (zip)
                {
                    // Record UTF-8 explicitly so readers need no local Windows code page.
                    check(archive_write_set_format_option(writer, format, "hdrcharset", "UTF-8"),
                          writer);
                }
                if (profile.max_level_ != 0)
                {
                    check(archive_write_set_format_option(writer, format, "compression-level",
                                                          value.c_str()),
                          writer);
                }
                check(archive_write_set_format_option(writer, format, "compression",
                                                      std::string(profile.codec_).c_str()),
                      writer);
            }
            else
            {
                check(archive_write_set_format_pax_restricted(writer), writer);
                if (profile.method_ != "tar")
                {
                    check(archive_write_add_filter_by_name(writer,
                                                           std::string(profile.method_).c_str()),
                          writer);
                    if (profile.max_level_ != 0)
                    {
                        check(archive_write_set_filter_option(writer, nullptr, "compression-level",
                                                              value.c_str()),
                              writer);
                    }
                }
            }
            if (profile.method_ == "tar")
            {
                check(archive_write_set_bytes_per_block(writer, std::to_underlying(tar_block_size)),
                      writer);
            }
            check(archive_write_set_bytes_in_last_block(writer, 1), writer);
        }

        auto linkOrJunction(const fs::path& path) -> bool
        {
#ifdef _WIN32
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES)
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
            return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
            return fs::is_symlink(fs::symlink_status(path));
#endif
        }

        void checkEntryName(const fs::path& name)
        {
            if (name.empty() || name.has_root_path())
                throw std::invalid_argument("Invalid relative archive name");
            for (const auto& part : name)
                if (!utils::filesystem::validUploadFileName(part) ||
                    part.native().find_first_of(fs::path("\\:").native()) !=
                        fs::path::string_type::npos)
                    throw std::invalid_argument("Invalid archive component");
        }

        void addEntry(archive* writer, const fs::path& path, const fs::path& relative,
                      const ArchiveProfile& profile, const ExtractionProgress& progress,
                      bool tree = false, std::FILE* verified = nullptr,
                      const delta::DeltaPlan* patch = nullptr)
        {
            if (tree)
                checkEntryName(relative);
            if (progress.stop_.stop_requested())
                throw std::runtime_error("Compression stopped");
            const auto status = fs::symlink_status(path);
            const bool directory = fs::is_directory(status);
            if (!directory && !fs::is_regular_file(status))
            {
                if (tree)
                    throw std::runtime_error("Unsupported or missing archive entry");
                return;
            }
            std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(),
                                                                                archive_entry_free);
            if (!entry)
            {
                throw std::bad_alloc();
            }
            archive_entry_copy_pathname_w(entry.get(), relative.generic_wstring().c_str());
            archive_entry_set_filetype(entry.get(), directory ? AE_IFDIR : AE_IFREG);
            archive_entry_set_perm(entry.get(), directory ? 0755 : 0644);
            auto remaining = directory ? 0 : fs::file_size(path);
            const auto size_before = remaining;
            if (directory && progress.directory_)
                progress.directory_();
            if (!directory && progress.update_)
                progress.update_(relative, size_before, 0);
            // This libarchive ZIP/LZMA writer emits an invalid stream for a zero-byte member.
            if (profile.method_ == "zip" && profile.codec_ == "lzma")
            {
                check((remaining != 0u) ? archive_write_zip_set_compression_lzma(writer)
                                        : archive_write_zip_set_compression_store(writer),
                      writer);
            }
            if (patch && (!verified || directory || patch->size_ != size_before))
                throw std::runtime_error("SOURCE_CHANGED");
            archive_entry_set_size(entry.get(),
                                   static_cast<la_int64_t>(patch ? patch->literal_ : remaining));
            const auto modified = fs::file_time_type::clock::to_sys(fs::last_write_time(path));
            archive_entry_set_mtime(
                entry.get(),
                std::chrono::duration_cast<std::chrono::seconds>(modified.time_since_epoch())
                    .count(),
                0);
            check(archive_write_header(writer, entry.get()), writer);
            if (remaining != 0u)
            {
                std::ifstream input;
                if (!verified)
                    input.open(path, std::ios::binary);
                std::array<char, block_size> buffer;
                std::size_t cursor{};
                std::uint64_t available = patch ? 0 : remaining;
                while (remaining != 0u)
                {
                    if (patch && !available)
                    {
                        const auto& op = patch->ops_.at(cursor++);
                        if (op.copy_)
                        {
                            remaining -= op.length_;
                            if (progress.update_)
                                progress.update_(relative, size_before, size_before - remaining);
                            continue;
                        }
                        delta::seek(verified, op.offset_);
                        available = op.length_;
                    }
                    auto size = std::min<std::uintmax_t>(available, buffer.size());
                    available -= size;
                    if (verified ? std::fread(buffer.data(), 1, size, verified) != size
                                 : !input.read(buffer.data(), static_cast<std::streamsize>(size)))
                    {
                        throw std::runtime_error(
                            "File changed or could not be read during compression");
                    }
                    if (archive_write_data(writer, buffer.data(), size) !=
                        static_cast<la_ssize_t>(size))
                    {
                        throw std::runtime_error("Failed to write archive entry");
                    }
                    remaining -= size;
                    if (progress.stop_.stop_requested())
                        throw std::runtime_error("Compression stopped");
                    if (progress.update_)
                        progress.update_(relative, size_before, size_before - remaining);
                }
            }
            if (!directory && (tree || progress.encoded_) &&
                (fs::file_size(path) != size_before ||
                 fs::file_time_type::clock::to_sys(fs::last_write_time(path)) != modified))
                throw std::runtime_error("File changed during compression");
            check(archive_write_finish_entry(writer), writer);
            if (!directory && progress.completed_)
                progress.completed_();
        }

        void addPlanned(archive* writer, const ArchiveInput& in, const ArchiveProfile& profile,
                        const ExtractionProgress& progress)
        {
            if (progress.stop_.stop_requested())
                throw std::runtime_error("Compression stopped");
            auto file = detail::verifySource(in, in.member_ == ArchiveMember::regular);
            if (in.member_ == ArchiveMember::regular || in.member_ == ArchiveMember::directory)
            {
                addEntry(writer, in.source_, in.entry_name_, profile, progress, true, file.get(),
                         in.delta_.get());
                detail::verifySource(in, false);
                return;
            }
            checkEntryName(in.entry_name_);
            std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(),
                                                                                archive_entry_free);
            if (!entry)
                throw std::bad_alloc();
            const bool symbolic = in.member_ == ArchiveMember::symbolic;
            archive_entry_copy_pathname_w(entry.get(), in.entry_name_.generic_wstring().c_str());
            archive_entry_set_filetype(entry.get(), symbolic ? AE_IFLNK : AE_IFREG);
            archive_entry_set_perm(entry.get(), symbolic ? 0777 : 0644);
            archive_entry_set_size(entry.get(), 0);
            if (symbolic)
                archive_entry_copy_symlink_w(entry.get(), in.target_.generic_wstring().c_str());
            else
                archive_entry_copy_hardlink_w(entry.get(), in.target_.generic_wstring().c_str());
            check(archive_write_header(writer, entry.get()), writer);
            check(archive_write_finish_entry(writer), writer);
            if (progress.link_)
                progress.link_(symbolic);
        }

        auto checkedRelativePath(const wchar_t* name) -> fs::path
        {
            if ((name == nullptr) || ((*name) == 0u))
            {
                throw InvalidArchive("Missing archive pathname");
            }
            fs::path path(name);
            if (path.has_root_path())
            {
                throw InvalidArchive("Absolute archive pathname");
            }
            for (const auto& part : path)
            {
                if (part.empty() || part == ".")
                {
                    continue;
                }
                auto text = part.wstring();
                if (part == ".." || text.find_first_of(L":\\") != std::wstring::npos ||
                    text.back() == L'.' || text.back() == L' ')
                {
                    throw InvalidArchive("Invalid archive pathname");
                }
#ifdef _WIN32
                if (text.find_first_of(L"<>|\"?*") != std::wstring::npos ||
                    std::ranges::any_of(text, [](wchar_t letter) -> bool { return letter < L' '; }))
                {
                    throw InvalidArchive("Invalid Windows archive pathname");
                }
                auto device = text.substr(0, text.find(L'.'));
                while (!device.empty() && device.back() == L' ')
                {
                    device.pop_back();
                }
                std::ranges::transform(device, device.begin(),
                                       [](wchar_t c) -> wint_t { return std::towupper(c); });
                if (device == L"NUL" || device == L"CON" || device == L"AUX" || device == L"PRN" ||
                    device == L"CONIN$" || device == L"CONOUT$" ||
                    (device.size() == 4 &&
                     (device.starts_with(L"COM") || device.starts_with(L"LPT")) &&
                     std::wstring_view(L"0123456789¹²³").contains(device.back())))
                {
                    throw InvalidArchive("Reserved device name in archive");
                }
#endif
            }
            return path.lexically_normal();
        }

        void checkRead(int result, archive* reader)
        {
            if (result != ARCHIVE_OK)
            {
                if (archive_errno(reader) == ENOMEM)
                {
                    throw std::bad_alloc();
                }
                const auto* message = archive_error_string(reader);
                throw InvalidArchive(message != nullptr ? message : "Invalid archive");
            }
        }

        void checkMethod(archive* reader, std::string_view method)
        {
            if (method.empty())
            {
                return;
            }
            const auto format = archive_format(reader) & ARCHIVE_FORMAT_BASE_MASK;
            int expected = ARCHIVE_FORMAT_TAR;
            if (method == "zip")
            {
                expected = ARCHIVE_FORMAT_ZIP;
            }
            else if (method == "7z")
            {
                expected = ARCHIVE_FORMAT_7ZIP;
            }
            // The read-side display name for the historic .Z filter is "compress (.Z)".
            const char* filter = archive_filter_code(reader, 0) == ARCHIVE_FILTER_COMPRESS
                                     ? "compress"
                                     : archive_filter_name(reader, 0);
            const bool plain = method == "zip" || method == "7z" || method == "tar";
            if (format != expected || filter == nullptr ||
                (plain ? std::string_view(filter) != "none" : method != filter))
            {
                throw InvalidArchive("Archive does not match the declared method");
            }
        }

        void unpack(archive* reader, const fs::path& root, std::string_view method,
                    const FileStarted& file_started, const ExtractionProgress& progress)
        {
            archive_entry* entry{};
            std::array<char, block_size> buffer{};
            auto result = archive_read_next_header(reader, &entry);
            if (result != ARCHIVE_EOF)
            {
                checkRead(result, reader);
            }
            checkMethod(reader, method);
            if (progress.detected_)
            {
                const auto* format = archive_format_name(reader);
                const auto* filter = archive_filter_name(reader, 0);
                progress.detected_(format ? format : "", filter ? filter : "");
            }
            std::optional<detail::ExtractionDirectory> destination;
            if (!progress.stage_)
                destination.emplace(root);
            for (; result != ARCHIVE_EOF; result = archive_read_next_header(reader, &entry))
            {
                if (progress.stop_.stop_requested())
                    throw std::runtime_error("Extraction stopped");
                checkRead(result, reader);
                const auto output = checkedRelativePath(archive_entry_pathname_w(entry));
                if (utils::filesystem::reservedUploadPath(root / output))
                    throw InvalidArchive("Reserved upload path");
                const auto type = archive_entry_filetype(entry);
                const auto* sym = archive_entry_symlink_w(entry);
                const auto* hard = archive_entry_hardlink_w(entry);
                if (sym || hard || archive_entry_symlink(entry) || archive_entry_hardlink(entry))
                {
                    if (!progress.stage_ || !progress.stage_->acceptsLinks() ||
                        !supportsLinks(method) || (sym != nullptr) == (hard != nullptr) ||
                        (sym && type != AE_IFLNK) || (hard && type != AE_IFREG && type != 0) ||
                        archive_entry_size(entry) != 0)
                        throw InvalidArchive("Unsupported archive link");
                    progress.stage_->link(output, fs::path(sym ? sym : hard), sym != nullptr);
                    continue;
                }
                if (progress.entry_)
                    progress.entry_(output, type == AE_IFDIR,
                                    archive_entry_size_is_set(entry) ? archive_entry_size(entry)
                                                                     : -1);
                if (type != AE_IFREG && type != AE_IFDIR)
                {
                    throw InvalidArchive("Unsupported archive entry");
                }
                if (type == AE_IFDIR)
                {
                    // Many tar/cpio writers emit an explicit entry for the archive root.
                    if (method.empty() && output == ".")
                        continue;
                    if (progress.stage_)
                        progress.stage_->directory(output);
                    else
                    {
                        const detail::ExtractionDirectory directory(*destination, output);
                    }
                    continue;
                }
                if (!output.has_filename() || output == ".")
                {
                    throw InvalidArchive("Missing archive filename");
                }
                std::optional<detail::ExtractionDirectory> parent;
                if (!progress.stage_)
                    parent.emplace(*destination, output.parent_path());
                if (file_started)
                {
                    file_started();
                }
                std::uint64_t written = 0;
                const auto report = [&]
                {
                    if (progress.stop_.stop_requested())
                        throw std::runtime_error("Extraction stopped");
                    if (progress.update_)
                        progress.update_(
                            output,
                            archive_entry_size_is_set(entry) ? archive_entry_size(entry) : -1,
                            written);
                };
                // A staged open decides whether to keep the target, even for a zero-length entry.
                if (!progress.stage_)
                    report();
                else if (progress.stop_.stop_requested())
                    throw std::runtime_error("Extraction stopped");
                const auto* patch = progress.delta_ ? progress.delta_() : nullptr;
                auto readLiteral = [&](std::span<char> b) -> std::size_t
                {
                    auto n = archive_read_data(reader, b.data(), b.size());
                    if (n < 0)
                        throw InvalidArchive("Invalid delta payload");
                    return static_cast<std::size_t>(n);
                };
                if (patch && !progress.stage_)
                    throw InvalidArchive("Delta requires staged extraction");
                auto entry_file =
                    patch ? progress.stage_->reconstruct(output, *patch, readLiteral, progress)
                    : progress.stage_
                        ? progress.stage_->open(
                              output,
                              archive_entry_size_is_set(entry) && archive_entry_size(entry) >= 0
                                  ? std::optional<std::uint64_t>(archive_entry_size(entry))
                                  : std::nullopt)
                        : StagedExtraction::ExtractionFile{parent->replaceFile(output.filename())};
                if (progress.stage_ && !patch)
                    report();
                auto& file = entry_file.file_;
                la_ssize_t size{};
                while (!patch &&
                       (size = archive_read_data(reader, buffer.data(), buffer.size())) > 0)
                {
                    if (progress.stop_.stop_requested())
                        throw std::runtime_error("Extraction stopped");
                    const auto count = static_cast<std::size_t>(size);
                    if (progress.stage_)
                    {
                        if (progress.payload_)
                            progress.payload_({buffer.data(), count});
                        progress.stage_->consume(entry_file, {buffer.data(), count},
                                                 progress.stop_);
                    }
                    else if (std::fwrite(buffer.data(), 1, count, file.get()) != count)
                    {
                        throw std::system_error(errno, std::generic_category(),
                                                "Write extracted file");
                    }
                    written += count;
                    report();
                }
                if (size < 0)
                {
                    checkRead(ARCHIVE_FATAL, reader);
                }
                if (progress.stage_)
                    progress.stage_->complete(entry_file, progress.stop_);
                if (progress.stage_ && file)
                {
                    std::optional<std::int64_t> modified;
                    if (archive_entry_mtime_is_set(entry))
                        modified = archive_entry_mtime(entry);
                    progress.stage_->finish(file.get(), modified);
                }
                if (file && std::fclose(file.release()) != 0)
                {
                    throw std::system_error(errno, std::generic_category(), "Close extracted file");
                }
                if (progress.completed_)
                    progress.completed_();
            }
            checkRead(archive_read_close(reader), reader);
        }

        struct Input
        {
                const ArchiveSource& source_;
                std::vector<char> buffer_ = std::vector<char>(block_size);
                std::size_t prefix_size_ = 0;
                std::exception_ptr failure_;
                auto pull() -> std::size_t
                {
                    const auto size = source_(buffer_);
                    if (size > buffer_.size())
                    {
                        throw std::runtime_error("Invalid archive source size");
                    }
                    return size;
                }
                static auto read(archive* /*unused*/, void* context, const void** bytes) noexcept
                    -> la_ssize_t
                {
                    auto& input = *static_cast<Input*>(context);
                    try
                    {
                        *bytes = input.buffer_.data();
                        return (input.prefix_size_ != 0u) ? std::exchange(input.prefix_size_, 0)
                                                          : input.pull();
                    }
                    catch (...)
                    {
                        input.failure_ = std::current_exception();
                        return -1;
                    }
                }
        };

        auto makeReader(bool seekable, std::string_view method)
        {
            std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(),
                                                                          archive_read_free);
            if (!reader)
            {
                throw std::bad_alloc();
            }
            // The library may warn about optional external helpers; individual reads still report
            // errors.
            if (archive_read_support_filter_all(reader.get()) < ARCHIVE_WARN)
            {
                check(ARCHIVE_FATAL, reader.get());
            }
            check(archive_read_support_format_tar(reader.get()), reader.get());
            // Java emits UTF-8 in ordinary TAR headers, even without a PAX charset.
            // Apply this to URL streams too. Local files retain their native fallback.
            if (!seekable || !method.empty())
            {
                check(archive_read_set_format_option(reader.get(), "tar", "hdrcharset", "UTF-8"),
                      reader.get());
            }
            if (method.empty())
            {
                // Direct links and the web extractor accept additional file archives.
                // Do not turn arbitrary input into a single raw file or an mtree manifest.
                check(archive_read_support_format_rar(reader.get()), reader.get());
                check(archive_read_support_format_rar5(reader.get()), reader.get());
                check(archive_read_support_format_cab(reader.get()), reader.get());
                check(archive_read_support_format_cpio(reader.get()), reader.get());
                check(archive_read_support_format_lha(reader.get()), reader.get());
                check(archive_read_support_format_ar(reader.get()), reader.get());
                check(archive_read_support_format_xar(reader.get()), reader.get());
                check(archive_read_support_format_iso9660(reader.get()), reader.get());
            }
            check(archive_read_support_format_7zip(reader.get()), reader.get());
            check(seekable ? archive_read_support_format_zip(reader.get())
                           : archive_read_support_format_zip_streamable(reader.get()),
                  reader.get());
            return reader;
        }
    } // namespace

    TemporaryDirectory::TemporaryDirectory(const fs::path& parent)
    {
        do
        {
            path_ = parent / boost::uuids::to_string(boost::uuids::random_generator()());
        }
        while (!fs::create_directory(path_));
    }
    TemporaryDirectory::~TemporaryDirectory()
    {
        std::error_code error;
        if (!path_.empty())
        {
            fs::remove_all(path_, error);
        }
    }

    auto archiveSourceVersion(const fs::path& source) -> std::string
    {
        auto path = source.root_path();
        for (const auto& part : source.relative_path())
        {
            path /= part;
            if (linkOrJunction(path) || utils::filesystem::reservedUploadPath(path))
                throw std::system_error(std::make_error_code(std::errc::permission_denied));
        }
        if (fs::is_directory(source))
            return "dir:" + std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
                                               fs::last_write_time(source).time_since_epoch())
                                               .count());
        if (const auto info = utils::filesystem::uploadSnapshot(source, false))
            return info->version();
        throw std::invalid_argument("Unsupported archive source");
    }

    namespace
    {
        std::atomic<const fs::path*> temporary_root{};
    }
    auto existingArchiveRoot() noexcept -> const fs::path* { return temporary_root.load(); }
    auto archiveTemporaryRoot() -> const fs::path&
    {
        static TemporaryDirectory temporary(fs::canonical(fs::temp_directory_path()));
        temporary_root.store(&temporary.location());
        return temporary.location();
    }

    auto archiveProfiles() -> std::span<const ArchiveProfile> { return profiles; }
    auto findProfile(std::string_view method, std::string_view codec) -> const ArchiveProfile*
    {
        for (const auto& profile : profiles)
        {
            if (profile.method_ == method && (codec.empty() || codec == profile.codec_))
            {
                return &profile;
            }
        }
        return nullptr;
    }

    auto ArchiveEnumeration::next() -> std::optional<ArchiveInput>
    {
        while (!inputs_.empty())
        {
            const auto& root = inputs_.front();
            if (root.member_ != ArchiveMember::original)
            {
                inputs_ = inputs_.subspan(1);
                return root;
            }
            const bool tree = root.layout_ == ArchiveLayout::relative;
            auto verify = [&]
            {
                if (tree && archiveSourceVersion(root.source_) != root.version_)
                    throw std::runtime_error("Archive source changed");
            };
            if (!active_)
            {
                verify();
                source_ = tree ? root.source_ : fs::canonical(root.source_);
                if (filesystem::reservedUploadPath(source_))
                    throw std::system_error(std::make_error_code(std::errc::permission_denied));
                const auto& name = root.entry_name_;
                if ((tree && name.empty()) ||
                    (!tree && !name.empty() &&
                     (name != name.filename() || name == "." || name == "..")))
                    throw std::invalid_argument("Invalid archive name");
                active_ = true;
                if (fs::is_regular_file(source_))
                    return ArchiveInput{source_, name.empty() ? source_.filename() : name,
                                        root.layout_};
                if (!fs::is_directory(source_))
                    throw std::invalid_argument("Unsupported archive input");
                it_ = fs::recursive_directory_iterator(source_);
                if (!name.empty())
                    return ArchiveInput{source_, name, root.layout_};
            }
            if (std::exchange(advance_, false))
                ++it_;
            if (it_ != fs::recursive_directory_iterator{})
            {
                advance_ = true;
                const auto& path = it_->path();
                const auto* temp = existingArchiveRoot();
                if ((tree && linkOrJunction(path)) || (temp && path == *temp) ||
                    filesystem::reservedUploadPath(path))
                {
                    it_.disable_recursion_pending();
                    return ArchiveInput{};
                }
                return ArchiveInput{path, root.entry_name_ / path.lexically_relative(source_),
                                    root.layout_};
            }
            verify();
            active_ = false;
            inputs_ = inputs_.subspan(1);
        }
        return {};
    }

    void writeArchive(const fs::path& input, const ArchiveProfile& profile, int level,
                      const ArchiveSink& sink)
    {
        const ArchiveInput entry{.source_ = input, .entry_name_ = {}};
        writeArchive(std::span(&entry, 1), profile, level, sink);
    }

    void writeArchive(std::span<const ArchiveInput> inputs, const ArchiveProfile& profile,
                      int level, const ArchiveSink& sink, const ExtractionProgress& progress,
                      TarBlockSize tar_block_size)
    {
        const ArchiveLocale locale;
        Output output{.sink_ = sink, .failure_ = {}};
        std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(),
                                                                       archive_write_free);
        if (!writer)
        {
            throw std::bad_alloc();
        }
        configure(writer.get(), profile, level, tar_block_size);
        try
        {
            check(archive_write_open(writer.get(), &output, nullptr, Output::write, nullptr),
                  writer.get());
            ArchiveEnumeration cursor(inputs);
            while (auto input = cursor.next())
            {
                if (input->entry_name_.empty())
                    continue;
                if (input->member_ != ArchiveMember::original)
                {
                    if (!supportsLinks(profile.method_))
                        throw std::invalid_argument("Links require tar");
                    if (input->omit_)
                        detail::verifySource(*input, false);
                    else
                        addPlanned(writer.get(), *input, profile, progress);
                }
                else
                    addEntry(writer.get(), input->source_, input->entry_name_, profile, progress,
                             input->layout_ == ArchiveLayout::relative);
            }
            if (!inputs.empty() && inputs.front().member_ != ArchiveMember::original)
                for (const auto& in : inputs)
                {
                    if (progress.stop_.stop_requested())
                        throw std::runtime_error("Compression stopped");
                    detail::verifySource(in, false);
                }
            check(archive_write_close(writer.get()), writer.get());
        }
        catch (...)
        {
            archive_write_fail(writer.get());
            if (output.failure_)
            {
                std::rethrow_exception(output.failure_);
            }
            throw;
        }
    }

    void extractArchive(const fs::path& archive_path, const fs::path& destination,
                        std::string_view method, const FileStarted& file_started,
                        const ExtractionProgress& progress)
    {
        const ArchiveLocale locale;
        auto reader = makeReader(true, method);
        checkRead(
            archive_read_open_filename_w(reader.get(), archive_path.wstring().c_str(), block_size),
            reader.get());
        unpack(reader.get(), destination, method, file_started, progress);
    }

    void extractArchive(const ArchiveSource& source, const fs::path& destination,
                        std::string_view method, const FileStarted& file_started,
                        const ExtractionProgress& progress)
    {
        const ArchiveLocale locale;
        Input input{.source_ = source};
        constexpr std::string_view signature("7z\xbc\xaf\x27\x1c", 6);
        while (input.prefix_size_ < signature.size())
        {
            auto tail = std::span(input.buffer_)
                            .subspan(input.prefix_size_, signature.size() - input.prefix_size_);
            const auto size = source(tail);
            if (size == 0u)
            {
                break;
            }
            if (size > tail.size())
            {
                throw std::runtime_error("Invalid archive source size");
            }
            input.prefix_size_ += size;
        }
        if (std::string_view(input.buffer_.data(), input.prefix_size_) == signature)
        {
            TemporaryDirectory temporary(archiveTemporaryRoot());
            const auto spool = temporary.location() / "input.7z";
            std::ofstream file(spool, std::ios::binary);
            file.exceptions(std::ios::failbit | std::ios::badbit);
            for (auto size = input.prefix_size_; size != 0u; size = input.pull())
            {
                file.write(input.buffer_.data(), size);
            }
            file.close();
            extractArchive(spool, destination, method, file_started, progress);
            return;
        }
        auto reader = makeReader(false, method);
        try
        {
            checkRead(archive_read_open(reader.get(), &input, nullptr, Input::read, nullptr),
                      reader.get());
            unpack(reader.get(), destination, method, file_started, progress);
        }
        catch (...)
        {
            if (input.failure_)
            {
                std::rethrow_exception(input.failure_);
            }
            throw;
        }
    }
} // namespace netdisk::utils::compression
