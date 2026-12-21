#pragma once

#include "netdisk-cpp/service/generic/transfer/BatchDownload.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>

namespace netdisk::service::transfer
{
    struct BatchInfo
    {
            std::string id_, path_;
            std::int64_t expires_{};
            std::uint32_t files_{}, directories_{};
            std::uint64_t bytes_{};
    };
    struct BatchExport
    {
            BatchInfo info_;
            struct Item
            {
                    std::string name_, key_;
            };
            std::vector<Item> items_;
    };
    struct BatchAccess
    {
            std::int64_t owner_;
            std::string username_, digest_;
            std::filesystem::path source_;
            std::string version_, alias_;
            std::shared_ptr<const std::string> script_;
    };
    struct BatchBusy : std::runtime_error
    {
            BatchBusy() : std::runtime_error("Too many batch downloads") {}
    };
    class BatchDownloadService
    {
        public:
            using Active = std::function<bool(std::string_view, std::string_view)>;
            BatchDownloadService(Active active, std::stop_token stop);
            // The caller authenticates the token before calling create.
            auto create(std::int64_t owner, const std::string& token, std::string_view path,
                        boost::asio::random_access_file& file, const std::function<void()>& check)
                -> BatchExport;
            auto list(std::int64_t owner) -> std::vector<BatchInfo>;
            void revokeSession(std::int64_t owner, std::string_view digest);
            auto revoke(std::int64_t owner, std::string_view id) -> bool;
            auto lookup(std::string_view name, std::string_view key) -> std::optional<BatchAccess>;

        private:
            struct Entry
            {
                    std::int64_t owner_;
                    std::string username_, digest_;
                    BatchInfo info_;
                    BatchDownloadManifest manifest_;
                    std::map<std::string, std::size_t> grants_;
                    std::shared_ptr<const std::string> script_;
                    bool ready_{};
            };
            Active active_;
            std::mutex mutex_;
            std::map<std::string, Entry, std::less<>> entries_;
            std::stop_token stop_;
            std::stop_callback<std::function<void()>> cleanup_;
            void prune(std::int64_t owner);
    };
    auto batchRestoreScript(const BatchDownloadManifest& manifest) -> std::string;
} // namespace netdisk::service::transfer
