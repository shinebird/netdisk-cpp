#pragma once
#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace netdisk::service::transfer
{
    auto pathText(const std::filesystem::path& p) -> std::string;
    auto localPath(std::string_view s) -> std::filesystem::path;
    class UploadSource
    {
            std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, std::fclose};
            std::vector<char> block_;
            utils::Sha256 confirmed_, candidate_;
            std::uint64_t offset_{}, size_{};
            std::string identity_, part_;
            void read(std::size_t n);

        public:
            explicit UploadSource(const std::filesystem::path& path);
            void check() const;
            void restore(std::uint64_t offset, std::string_view digest, std::stop_token stop);
            auto match(std::uint64_t basis, std::string_view signatures, std::stop_token stop)
                -> utils::delta::DeltaPlan;
            void prepare(std::size_t limit);
            void accept(std::uint64_t end, std::string_view digest);
            auto ordinary(std::size_t limit) -> std::string_view;
            auto offset() const { return offset_; }
            auto size() const { return size_; }
            auto identity() const -> const std::string& { return identity_; }
            auto data() const -> std::string_view { return {block_.data(), block_.size()}; }
            auto part() const -> const std::string& { return part_; }
            auto digest() const -> std::string { return confirmed_.digest(); }
    };
} // namespace netdisk::service::transfer
