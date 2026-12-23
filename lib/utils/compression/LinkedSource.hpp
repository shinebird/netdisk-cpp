#pragma once

#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <cstdio>
#include <memory>

namespace netdisk::utils::compression::detail
{
    using InputFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    auto verifySource(const ArchiveInput& input, bool read) -> InputFile;
} // namespace netdisk::utils::compression::detail
