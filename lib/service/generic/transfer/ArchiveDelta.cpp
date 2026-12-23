#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"

#include <algorithm>
#include <charconv>

namespace netdisk::service::transfer
{
    namespace
    {
        namespace delta = utils::delta;
        namespace archive = utils::compression;
        constexpr auto page_size = delta::page_blocks * delta::signature_bytes;
        void require(bool value)
        {
            if (!value)
                throw std::invalid_argument("INVALID_DELTA_PLAN");
        }
        auto eligible(std::uint64_t n) -> bool
        {
            return n >= delta::min_size && n <= delta::max_size;
        }
        auto openFile(const ManifestEntry& entry, bool source)
        {
            auto& file = entry.local_.value();
            return archive::openContent(file.path_, file.version_,
                                        source ? entry.size_ : entry.existing_size_);
        }
    } // namespace
    // All per-file decisions are appended in manifest order after the v1 file decisions.
    void IncrementalPlan::finishDelta(std::string_view wire)
    {
        auto& e = entries_.at(index_);
        auto& d = *stats_.delta_;
        feed(wire);
        stats_.destination_read_ += e.existing_size_;
        if (wire.size() < 32)
        {
            std::uint64_t read{};
            auto [end, ec] = std::from_chars(wire.data(), wire.data() + wire.size(), read);
            require(ec == std::errc{} && end == wire.data() + wire.size() && read <= e.size_);
            stats_.source_read_ += read;
            ++d.fallback_files_;
        }
        else
        {
            auto plan =
                std::make_shared<delta::DeltaPlan>(delta::decode(wire, e.existing_size_, e.size_));
            require(e.digest_.empty() || e.digest_ == plan->digest_);
            auto cost = 256 + plan->ops_.capacity() * sizeof(delta::Instruction);
            charge(cost);
            patch_bytes_ += cost;
            e.action_ = 'P';
            e.digest_ = plan->digest_;
            stats_.source_read_ += e.size_;
            d.reused_blocks_ += plan->blocks_;
            d.reused_bytes_ += e.size_ - plan->literal_;
            d.literal_bytes_ += plan->literal_;
            d.instruction_bytes_ += wire.size();
            ++d.patched_files_;
            patches_.emplace(index_, std::move(plan));
        }
        ++index_;
        offset_ = 0;
        std::string{}.swap(buffer_);
        next_ = source() ? "delta-source" : "delta-probe";
    }
    auto IncrementalPlan::advanceDelta(const IncrementalFrame& f, std::stop_token stop)
        -> IncrementalFrame
    {
        IncrementalFrame out;
        out.version_ = 2;
        auto begin = [&](const ManifestEntry& e)
        {
            feed(std::to_string(index_));
            feed(std::to_string(e.existing_size_));
            feed(std::to_string(delta::blockSize(e.existing_size_)));
        };
        auto& totals = *stats_.delta_;
        if (!source())
        {
            if (f.phase_ == "delta-probe")
            {
                require(!f.hasPage() &&
                        (next_ == "probe" || next_ == "delta-probe" || next_ == "signature"));
                while (index_ < entries_.size())
                {
                    auto& e = entries_[index_];
                    if (e.action_ == 'R' && eligible(e.size_) && eligible(e.existing_size_))
                        break;
                    ++index_;
                }
                if (index_ == entries_.size())
                {
                    next_ = "confirmed";
                    out.phase_ = "delta-confirm";
                    return out;
                }
                auto& e = entries_[index_];
                if (!offset_)
                    begin(e);
                auto file = openFile(e, false);
                out.phase_ = "signature";
                out.index_ = static_cast<std::uint32_t>(index_);
                out.base_size_ = e.existing_size_;
                out.page_ = delta::signatures(file.get(), out.base_size_, offset_, stop);
                feed(out.page_);
                totals.signature_bytes_ += out.page_.size();
                offset_ += out.page_.size() / delta::signature_bytes;
                out.last_ = offset_ * delta::blockSize(out.base_size_) >= out.base_size_;
                next_ = out.last_ ? "delta-plan" : "signature";
                return out;
            }
            require(next_ == "delta-plan" && f.phase_ == next_ && f.index_ == index_ &&
                    !f.base_size_ && !f.page_.empty() && f.page_.size() <= page_size &&
                    (f.last_ || f.page_.size() == page_size));
            require(buffer_.size() + f.page_.size() <= 32 + delta::max_instructions * 16);
            buffer_ += f.page_;
            if (f.last_)
                finishDelta(buffer_);
            out.phase_ = f.last_ ? "delta-confirm" : "delta-plan";
            return out;
        }
        if (f.phase_ == "delta-confirm")
        {
            require((next_ == "done" || next_ == "delta-source") && !f.hasPage());
            next_ = "confirmed";
            out.phase_ = next_;
            return out;
        }
        if (f.phase_ == "signature")
        {
            if (next_ == "done" || next_ == "delta-source")
            {
                require(f.index_ >= index_ && f.index_ < entries_.size() && eligible(f.base_size_));
                index_ = f.index_;
                auto& e = entries_[index_];
                require(e.action_ == 'R' && eligible(e.size_) && e.local_);
                e.existing_size_ = f.base_size_;
                begin(e);
                next_ = "signature";
            }
            require(next_ == "signature" && index_ == f.index_ &&
                    entries_.at(index_).existing_size_ == f.base_size_);
            auto bytes =
                ((f.base_size_ - 1) / delta::blockSize(f.base_size_) + 1) * delta::signature_bytes;
            if (buffer_.empty())
                buffer_.reserve(bytes);
            auto left = bytes - buffer_.size();
            require(f.page_.size() == std::min<std::uint64_t>(left, page_size) &&
                    f.last_ == (left <= page_size));
            feed(f.page_);
            totals.signature_bytes_ += f.page_.size();
            buffer_ += f.page_;
            if (!f.last_)
            {
                out.phase_ = "signature";
                return out;
            }
            auto& e = entries_[index_];
            auto file = openFile(e, true);
            auto plan = delta::match(file.get(), e.size_, f.base_size_, buffer_, stop);
            require(archive::contentVersion(e.local_->path_, e.size_) == e.local_->version_);
            if (plan.beneficial() &&
                patch_bytes_ + 256 + plan.ops_.size() * sizeof(delta::Instruction) <=
                    16UZ * 1024 * 1024)
                buffer_ = plan.encode();
            else
            {
#ifdef _WIN32
                auto read = _ftelli64(file.get());
#else
                auto read = ftello(file.get());
#endif
                require(read >= 0);
                buffer_ = std::to_string(read);
            }
            next_ = "delta-plan";
        }
        else
            require(f.phase_ == "delta-plan" && next_ == "delta-plan" && !f.hasPage());
        out.phase_ = "delta-plan";
        out.index_ = static_cast<std::uint32_t>(index_);
        out.page_ = buffer_.substr(offset_, page_size);
        offset_ += out.page_.size();
        out.last_ = offset_ == buffer_.size();
        if (out.last_)
            finishDelta(buffer_);
        return out;
    }
} // namespace netdisk::service::transfer
