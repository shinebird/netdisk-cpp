#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>
#include <tuple>
#include <utility>

#ifdef _WIN32
    #include <io.h>
    #include <share.h>
    #include <windows.h>
#else
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace netdisk::service::transfer
{
    auto pathText(const std::filesystem::path& p) -> std::string
    {
        auto u = p.u8string();
        return {u.begin(), u.end()};
    }
    auto localPath(std::string_view s) -> std::filesystem::path
    {
        if (s.contains('\0'))
            throw std::invalid_argument("Invalid path");
        return std::u8string(s.begin(), s.end());
    }
    namespace
    {
        auto inspect(std::FILE* f) -> std::pair<std::string, std::uint64_t>
        {
#ifdef _WIN32
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))),
                                            &info) ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)))
                throw std::runtime_error("Cannot inspect source");
            return {
                std::format("{}:{}:{}:{}:{}:{}:{}", info.dwVolumeSerialNumber, info.nFileIndexHigh,
                            info.nFileIndexLow, info.ftCreationTime.dwHighDateTime,
                            info.ftCreationTime.dwLowDateTime, info.ftLastWriteTime.dwHighDateTime,
                            info.ftLastWriteTime.dwLowDateTime),
                (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow};
#else
            struct stat st{};
            if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
                throw std::runtime_error("Cannot inspect source");
            return {std::format("{}:{}:{}:{}", st.st_dev, st.st_ino, st.st_mtim.tv_sec,
                                st.st_mtim.tv_nsec),
                    static_cast<std::uint64_t>(st.st_size)};
#endif
        }
    } // namespace
    UploadSource::UploadSource(const std::filesystem::path& path)
    {
        if (!std::filesystem::is_regular_file(path))
            throw std::invalid_argument("Expected a regular file");
#ifdef _WIN32
        file_.reset(_wfsopen(path.c_str(), L"rb", _SH_DENYWR));
#else
        file_.reset(std::fopen(path.c_str(), "rb"));
#endif
        if (!file_)
            throw std::runtime_error("Cannot open source");
        std::tie(identity_, size_) = inspect(file_.get());
    }
    void UploadSource::check() const
    {
        auto [stamp, length] = inspect(file_.get());
        if (stamp != identity_ || length != size_)
            throw std::runtime_error("Source changed");
    }
    void UploadSource::read(std::size_t n)
    {
        check();
        block_.resize(n);
        if (!n || std::fread(block_.data(), 1, n, file_.get()) != n)
            throw std::runtime_error("Short source read");
        check();
    }
    void UploadSource::restore(std::uint64_t offset, std::string_view digest, std::stop_token stop)
    {
        if (offset > size_)
            throw std::runtime_error("Invalid server offset");
        if (offset == offset_ + block_.size() && !part_.empty())
        {
            accept(offset, digest);
            return;
        }
        if (offset < offset_)
            throw std::runtime_error("Server offset regressed");
        if (offset > offset_)
        {
            if (!part_.empty())
                throw std::runtime_error("Unexpected concurrent write");
            while (offset_ != offset)
            {
                if (stop.stop_requested())
                    throw std::runtime_error("Paused");
                read(static_cast<std::size_t>(
                    std::min<std::uint64_t>(chunk_bytes, offset - offset_)));
                confirmed_.add(data());
                offset_ += block_.size();
            }
        }
        if (confirmed_.digest() != digest)
            throw std::runtime_error("Source prefix mismatch");
    }
    auto UploadSource::match(std::uint64_t basis, std::string_view signatures, std::stop_token stop)
        -> utils::delta::DeltaPlan
    {
        check();
        auto plan = utils::delta::match(file_.get(), size_, basis, signatures, stop);
        check();
        utils::delta::seek(file_.get(), offset_ + block_.size());
        return plan;
    }
    void UploadSource::prepare(std::size_t limit, bool prefix_only)
    {
        if (!part_.empty())
            return;
        read(static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset_, limit)));
        candidate_ = confirmed_.clone();
        candidate_.add(data());
        if (!offset_ || prefix_only)
            part_ = candidate_.digest();
        else
        {
            utils::Sha256 hash;
            hash.add(data());
            part_ = hash.digest();
        }
    }
    auto UploadSource::cloneCandidate() const -> utils::Sha256 { return candidate_.clone(); }
    auto UploadSource::prefetchNext(std::uint64_t start, std::size_t limit, utils::Sha256 base,
                                    bool prefix_only)
        -> std::tuple<std::vector<char>, utils::Sha256, std::string>
    {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - start, limit));
        std::vector<char> buf(n);
        check();
#ifdef _WIN32
        if (_fseeki64(file_.get(), static_cast<std::int64_t>(start), SEEK_SET))
            throw std::runtime_error("Seek failed");
#else
        if (fseeko(file_.get(), static_cast<off_t>(start), SEEK_SET))
            throw std::runtime_error("Seek failed");
#endif
        if (!n || std::fread(buf.data(), 1, n, file_.get()) != n)
            throw std::runtime_error("Short source read");
        check();
        base.add({buf.data(), buf.size()});
        std::string part;
        if (!start || prefix_only)
            part = base.digest();
        else
        {
            utils::Sha256 hash;
            hash.add({buf.data(), buf.size()});
            part = hash.digest();
        }
        return {std::move(buf), std::move(base), std::move(part)};
    }
    void UploadSource::installPrefetched(std::vector<char>&& block, utils::Sha256&& candidate,
                                         std::string&& part)
    {
        block_ = std::move(block);
        candidate_ = std::move(candidate);
        part_ = std::move(part);
    }
    void UploadSource::accept(std::uint64_t end, std::string_view digest)
    {
        if (part_.empty() || end != offset_ + block_.size() || digest != candidate_.digest())
            throw std::runtime_error("Bad server checkpoint");
        confirmed_ = std::move(candidate_);
        offset_ = end;
        part_.clear();
    }
    auto UploadSource::takeBlock() -> std::vector<char>
    {
        part_.clear();
        return std::move(block_);
    }
    void UploadSource::acceptStream(std::uint64_t end, utils::Sha256&& confirmed,
                                    std::string_view digest)
    {
        if (end < offset_ || end > size_ || confirmed.digest() != digest)
            throw std::runtime_error("Bad server checkpoint");
        confirmed_ = std::move(confirmed);
        offset_ = end;
        part_.clear();
        block_.clear();
    }
    auto UploadSource::readInto(std::uint64_t start, std::span<const std::span<char>> destinations,
                                utils::Sha256 base, bool prefix_only)
        -> std::pair<std::uint64_t, std::pair<utils::Sha256, std::string>>
    {
        if (start >= size_)
            throw std::runtime_error("Invalid read start");
        check();
#ifdef _WIN32
        if (_fseeki64(file_.get(), static_cast<std::int64_t>(start), SEEK_SET))
            throw std::runtime_error("Seek failed");
#else
        if (fseeko(file_.get(), static_cast<off_t>(start), SEEK_SET))
            throw std::runtime_error("Seek failed");
#endif
        std::uint64_t remaining = size_ - start;
        std::uint64_t total = 0;
        for (auto dst : destinations)
        {
            if (!remaining)
                break;
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, dst.size()));
            if (n && std::fread(dst.data(), 1, n, file_.get()) != n)
                throw std::runtime_error("Short source read");
            if (n)
                base.add({dst.data(), n});
            total += n;
            remaining -= n;
        }
        check();
        std::string part;
        if (!start || prefix_only)
            part = base.digest();
        return {
            total, {std::move(base), std::move(part)}
        };
    }
    auto UploadSource::readRaw(std::span<char> dst) -> std::size_t
    {
        const auto n =
            static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset_, dst.size()));
        if (!n)
            return 0;
        check();
        if (std::fread(dst.data(), 1, n, file_.get()) != n)
            throw std::runtime_error("Short source read");
        offset_ += n;
        return n;
    }
    auto UploadSource::ordinary(std::size_t limit) -> std::string_view
    {
        read(static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset_, limit)));
        offset_ += block_.size();
        return data();
    }
} // namespace netdisk::service::transfer
