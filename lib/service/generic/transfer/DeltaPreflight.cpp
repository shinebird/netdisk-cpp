#include "netdisk-cpp/service/generic/transfer/DeltaPreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/delta/DeltaCursor.hpp"
#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace delta = utils::delta;
    namespace archive = utils::compression;
    auto eligibleFile(std::uint64_t n) -> bool
    {
        return n >= delta::min_size && n <= delta::max_size;
    }
    void FileCandidate::inspect(bool source)
    {
        if (!utils::filesystem::validUploadFileName(path_.filename()) ||
            utils::filesystem::reservedUploadPath(path_))
            throw std::invalid_argument("Reserved file");
        exists_ = fs::exists(fs::symlink_status(path_));
        if (!exists_ && !source)
            return;
        if (!fs::is_regular_file(fs::symlink_status(path_)) ||
            (!source && !utils::filesystem::uploadSnapshot(path_, true)))
            throw std::invalid_argument("Expected regular file");
        size_ = fs::file_size(path_);
        version_ = archive::contentVersion(path_, size_);
    }
    void FileCandidate::verify() const
    {
        if (exists_ ? archive::contentVersion(path_, size_) != version_
                    : fs::exists(fs::symlink_status(path_)))
            throw archive::ContentChanged();
    }
    auto FileCandidate::signatures(std::stop_token stop) const -> std::string
    {
        if (!eligibleFile(size_))
            return {};
        auto file = archive::openContent(path_, version_, size_);
        auto blocks = (size_ - 1) / delta::blockSize(size_) + 1;
        std::string bytes;
        bytes.reserve(blocks * delta::signature_bytes);
        for (std::size_t i = 0; i < blocks; i += delta::page_blocks)
            bytes += delta::signatures(file.get(), size_, i, stop);
        verify();
        return bytes;
    }
    auto FileCandidate::match(std::uint64_t basis, std::string_view signatures, DeltaEstimate& e,
                              std::stop_token stop) const -> delta::DeltaPlan
    {
        if (signatures.empty())
            return {};
        auto file = archive::openContent(path_, version_, size_);
        std::uint64_t scanned{};
        auto plan = delta::match(file.get(), size_, basis, signatures, stop, &e.reason_, &scanned);
        accumulate(e.source_read_bytes_, scanned);
        verify();
        return plan;
    }
    void estimateFile(DeltaEstimate& e, bool upload, bool grpc, const FileProbeReply& base,
                      std::uint64_t size, const delta::DeltaPlan& plan, std::string reason,
                      std::uint64_t instructionBytes)
    {
        e.block_ = true;
        accumulate(e.logical_bytes_, size);
        auto& s = e.storage_;
        // Independent requests do not guarantee when a previous allocation is released.
        s.stage(size, base.basis_, false);
        if (base.available_)
            s.available_bytes_ =
                std::min(*base.available_, s.available_bytes_.value_or(UINT64_MAX));
        bool matched = !plan.ops_.empty();
        if (matched)
        {
            ++e.patched_files_;
            accumulate(e.literal_bytes_, plan.literal_);
            accumulate(e.reused_block_bytes_, size - plan.literal_);
            for (auto& op : plan.ops_)
            {
                if (op.copy_)
                    accumulate(e.reused_blocks_,
                               (op.length_ - 1) / delta::blockSize(base.basis_) + 1);
                else if (!upload)
                    ++e.download_ranges_;
            }
        }
        else
        {
            ++e.full_transfer_files_;
            accumulate(e.full_transfer_bytes_, size);
            ++e.fallback_files_;
            if (!base.exists_)
                reason = "MISSING_BASIS";
            else if (!eligibleFile(size))
                reason = size < delta::min_size ? "SOURCE_TOO_SMALL" : "SOURCE_TOO_LARGE";
            else if (!eligibleFile(base.basis_))
                reason = base.basis_ < delta::min_size ? "BASIS_TOO_SMALL" : "BASIS_TOO_LARGE";
            else if (reason.empty())
                reason = "INSUFFICIENT_SAVINGS";
            ++e.reasons_[reason];
            e.reason_ = reason;
        }
        if (upload)
        {
            // Count the actual P44 record boundaries. Whole-file fallback is a sequence of
            // literals.
            auto varint = [](std::uint64_t value)
            {
                std::uint64_t n = 1;
                while (value > 127)
                {
                    value >>= 7;
                    ++n;
                }
                return n;
            };
            auto field = [&](std::uint64_t n) { return n ? varint(n) + 1 : 0ULL; };
            auto count = [&](const delta::DeltaSlice& slice)
            {
                if (!grpc)
                    return;
                auto n = field(slice.output_offset_) +
                         (slice.copy_ ? field(slice.source_offset_) + field(slice.length_)
                                      : 1 + varint(slice.length_));
                accumulate(e.encoded_metadata_bytes_,
                           1 + varint(n + (slice.copy_ ? 0 : slice.length_)) + n);
            };
            if (matched)
            {
                delta::DeltaCursor cursor(plan);
                for (std::uint64_t at = 0; at < size;)
                {
                    auto op = cursor
                                  .next(std::min<std::uint64_t>(
                                      chunk_bytes, checkpoint_bytes - at % checkpoint_bytes))
                                  .value();
                    count(op);
                    at += op.length_;
                    instructionBytes += 16;
                }
            }
            else if (size)
            {
                instructionBytes = ((size - 1) / chunk_bytes + 1) * 16;
                if (grpc)
                    for (std::uint64_t at = 0; at < size;)
                    {
                        auto length = std::min<std::uint64_t>(chunk_bytes, size - at);
                        count({false, at, at, length});
                        at += length;
                    }
            }
        }
        accumulate(e.instruction_bytes_, instructionBytes);
        if (!grpc || !upload)
            accumulate(e.encoded_metadata_bytes_, instructionBytes);
    }
} // namespace netdisk::service::transfer
