#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace netdisk::service::transfer
{
    struct LocalUpload
    {
            std::string task_, id_, server_, username_, source_, identity_, directory_, name_,
                digest_;
            std::uint64_t size_{};
            bool confirmed_{};
            client::Protocol protocol_ = client::Protocol::http;
            std::uint16_t grpc_port_{};
            bool delta_{};
            std::uint64_t limit_{};
    };
    auto newTaskId() -> std::string;
    class UploadJournal
    {
            std::filesystem::path root_;
            auto path(const std::string& key) const -> std::filesystem::path;

        public:
            explicit UploadJournal(std::filesystem::path root);
            auto load(const std::string& key) const -> LocalUpload;
            auto list() const -> std::vector<LocalUpload>;
            void save(const LocalUpload& task) const;
            void erase(const std::string& key) const;
    };
} // namespace netdisk::service::transfer
