#pragma once
#include "netdisk-cpp/utils/Sha256.hpp"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <stop_token>

namespace netdisk::utils::compression
{
    struct ContentChanged : std::runtime_error
    {
            ContentChanged() : std::runtime_error("File changed during comparison") {}
    };
    auto contentVersion(const std::filesystem::path& path, std::uint64_t size) -> std::string;
    auto openContent(const std::filesystem::path& path, const std::string& version,
                     std::uint64_t size) -> std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    auto digestStep(const std::filesystem::path& path, const std::string& version,
                    std::uint64_t size, std::uint64_t& offset, Sha256& hash, std::stop_token stop)
        -> bool;
} // namespace netdisk::utils::compression
