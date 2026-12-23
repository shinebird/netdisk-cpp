#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"
#include "netdisk-cpp/utils/delta/DeltaCursor.hpp"

#include <iostream>
#include <stdexcept>

int main()
{
    using namespace netdisk::utils::delta;
    auto require = [](bool ok)
    {
        if (!ok)
            throw std::runtime_error("Invalid file delta");
    };
    constexpr std::uint64_t m = 1024 * 1024;
    DeltaPlan plan{
        32 * m,
        30 * m,
        m,
        0,
        std::string(32, 'x'),
        {{true, 0, 12 * m}, {false, 12 * m, m}, {true, 15 * m, 17 * m}}
    };
    DeltaCursor cursor(plan);
    cursor.seek(8 * m);
    auto slice = cursor.next(8 * m).value();
    require(slice.copy_ && slice.source_offset_ == 8 * m && slice.length_ == 4 * m);
    cursor.seek(12 * m + 377);
    slice = cursor.next(m).value();
    require(!slice.copy_ && slice.length_ == m - 377);
    slice = cursor.next(65536).value();
    require(slice.copy_ && slice.source_offset_ == 15 * m && slice.output_offset_ == 13 * m);
    cursor.seek(30 * m);
    require(!cursor.next(m));
    cursor.seek(0);
    require(cursor.next(m)->length_ == m);
    bool failed = false;
    try
    {
        cursor.seek(30 * m + 1);
    }
    catch (const std::invalid_argument&)
    {
        failed = true;
    }
    require(failed);
    auto grouped = netdisk::service::transfer::downloadSlices({{}, 30 * m, plan.encode()}, 32 * m);
    require(grouped.ops_.size() == 3 && grouped.literal_ == m);
    auto ranges = [&](unsigned count)
    {
        DeltaPlan sparse{32 * m};
        sparse.digest_ = plan.digest_;
        for (unsigned i = 0; i < count; ++i)
        {
            sparse.ops_.push_back({false, sparse.size_, 1});
            sparse.ops_.push_back({true, 65536ULL * i, 65536});
            sparse.size_ += 65537;
        }
        return netdisk::service::transfer::downloadSlices({{}, sparse.size_, sparse.encode()},
                                                          sparse.base_size_);
    };
    auto at_limit = ranges(256);
    require(at_limit.ops_.size() == 512 && at_limit.literal_ == 256);
    require(ranges(257).ops_.empty());

    // A short COPY from the tail of the old file may lie between two literals.
    plan.ops_ = {
        {false,      0,     1},
        { true, 32 * m,   377},
        {false,    378,     1},
        { true,      0, 8 * m}
    };
    grouped =
        netdisk::service::transfer::downloadSlices({{}, 8 * m + 379, plan.encode()}, 32 * m + 377);
    require(grouped.ops_.size() == 2 && grouped.literal_ == 379 && !grouped.ops_[0].copy_ &&
            grouped.ops_[0].length_ == 379 && grouped.ops_[1].copy_);
    std::cout
        << "PASS COPY and literal checkpoints, EOF, rewind, invalid positions and range limits\n";
}
