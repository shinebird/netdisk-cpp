#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"
#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"

#include <filesystem>
#include <utility>

namespace netdisk::service::transfer
{
    namespace delta = utils::delta;
    namespace fs = std::filesystem;
    namespace
    {
        auto eligible(std::uint64_t n) -> bool
        {
            return n >= delta::min_size && n <= delta::max_size;
        }
    } // namespace
    auto planDownload(boost::asio::random_access_file& handle, const FileDeltaQuery& q,
                      std::stop_token stop) -> FileDeltaReply
    {
        if (q.path_.size() > 32768 || (!q.version_.empty() && q.version_.size() != 64) ||
            (q.basis_size_ ? !eligible(q.basis_size_) ||
                                 q.signatures_.size() !=
                                     ((q.basis_size_ - 1) / delta::blockSize(q.basis_size_) + 1) *
                                         delta::signature_bytes
                           : !q.signatures_.empty()))
            throw UploadError(Issue::invalid, "Invalid download basis");
        const auto path = files::absolutePath(q.path_);
        if (!fs::is_regular_file(files::checkedStatus(path)))
            throw UploadError(Issue::missing, "Expected regular file");
        auto u = path.u8string();
        handle.open(reinterpret_cast<const char*>(u.c_str()), boost::asio::file_base::read_only);
        auto initial = snapshot(handle);
        if (!q.version_.empty() && q.version_ != initial.version_)
            throw UploadError(Issue::conflict, "Source changed");
        FileDeltaReply out{initial.version_, initial.size_};
        if (!q.basis_size_ || !eligible(initial.size_))
            return out;
        namespace archive = utils::compression;
        auto version = archive::contentVersion(path, initial.size_);
        auto input = archive::openContent(path, version, initial.size_);
        auto plan = delta::match(input.get(), initial.size_, q.basis_size_, q.signatures_, stop,
                                 &out.reason_, &out.scanned_);
        if (snapshot(handle).version_ != initial.version_ ||
            archive::contentVersion(path, initial.size_) != version)
            throw UploadError(Issue::conflict, "Source changed");
        if (!plan.ops_.empty())
            out.instructions_ = plan.encode();
        return out;
    }

    auto downloadSlices(const FileDeltaReply& reply, std::uint64_t basis, std::string* reason)
        -> delta::DeltaPlan
    {
        if (reply.instructions_.empty())
            return {};
        if (!eligible(basis) || !eligible(reply.size_))
            throw std::runtime_error("Invalid delta size");
        auto plan = delta::decode(reply.instructions_, basis, reply.size_);
        std::uint64_t pos{};
        unsigned ranges{};
        std::vector<delta::Instruction> ops;
        // Bridge small gaps between two network reads, preserving the logical offsets.
        for (auto op : plan.ops_)
        {
            if (!op.copy_)
            {
                if (ops.size() >= 2 && ops.back().copy_ && ops.back().length_ < 65536 &&
                    !ops[ops.size() - 2].copy_)
                {
                    auto gap = ops.back().length_;
                    ops.pop_back();
                    ops.back().length_ += gap + op.length_;
                    plan.literal_ += gap;
                }
                else if (!ops.empty() && !ops.back().copy_)
                    ops.back().length_ += op.length_;
                else
                {
                    ++ranges;
                    ops.push_back({false, pos, op.length_});
                }
            }
            else
                ops.push_back(op);
            pos += op.length_;
        }
        plan.ops_ = std::move(ops);
        if (ranges > 256 || !plan.beneficial())
        {
            if (reason)
                *reason = ranges > 256 ? "RANGE_LIMIT" : "INSUFFICIENT_SAVINGS";
            return {};
        }
        return plan;
    }
} // namespace netdisk::service::transfer
